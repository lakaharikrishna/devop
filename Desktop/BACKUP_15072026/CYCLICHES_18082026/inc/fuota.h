

#ifndef __FUOTA_H__
#define __FUOTA_H__

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <experimental/filesystem>
#include <iostream>
#include <memory>
#include <queue>
#include <string>
#include <sys/select.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "utility.h"

using namespace std;

#define FUOTA_DATA_QUERY 0x9
#define FUOTA_RESP_PACKET_TYPE 0xA
#define MESH_COMMISSION_PACKET_TYPE 0x3
#define COMMISSION_RESP_PACKET_TYPE 0x4
#define HES_START_BYTE 0x2E
#define MAXI_PATHS 15
#define CLIENT_TX_BUFFER_SIZE 1024
#define MAX_ROUTE_HOPS 10
#define FUOTA_PARENT_CMD 0x11
#define FUOTA_PARENT_RESP 0x12

class Client;        // forward declare
class MySqlDatabase; // forward declare

#pragma pack(1)
struct fuota_context
{
    std::string firmware_path;
    FILE *firmware_fp = nullptr;
    size_t firmware_size = 0;
    int flash_pages = 0;
    int flash_subpages = 0;
    size_t header_len = 0;
    bool valid = false;
};
#pragma pack()

#pragma pack(1)
struct route_entry
{
    unsigned char target_mac[8];
    unsigned char route_path[128]; // Multiple 4-byte MACs
    unsigned char hop_count;
};
#pragma pack()

#pragma pack(1)
struct alternate_path_info
{
    unsigned char meter_mac_address[8];
    unsigned char route_path[128];
    unsigned char hop_count;
    std::unique_ptr<alternate_path_info> next;
};
#pragma pack()

enum
{
    FILENOT_FOUND = 0,
    FILE_OPEN_FAILED = 1,
    FILE_SIZE_NULL = 2,
    INVALID_REQUEST = 3,
    READ_FAILED = 4,
    REQUERST_QUEUED = 5,
    NETWORK_SILENCE = 6,
    SECTOR_SIZE = 7,
    SEND_FIRMWAREINFO = 8,
    INTIMATE_FW_SIZE = 9,
    ERASEFLASH = 10,
    IMAGE_TRANSFER = 11,
    GET_P_SUB_PAGE_COUNT = 12,
    ENDOF_IMAGE_TF = 13,
    VERIFYIMAGE = 14,
    ACTIVATE_IMAGE = 15,
    WAITING_OF_ACTIVATE_STS = 16,
    GET_ACTIVATE_STS = 17,
    READ_FW_TARGET_NODE = 18,
    SILENCE_TARGET_NODE = 19,
    NETWORK_UNSILENCE = 20,
    FUOTA_SUCCESS = 21,
    RETRY_VIA_AP = 22,
    GATEWAY_DISCONNECTED = 23,
    RESUME_REQUEST = 24,
    RESUME_REQUEST_FAILED = 25,
    FUOTA_FAILED = 26,
    FLASH_WRITE_FAILED = 27,
    REQUEST_CANCELLED = 28,
    PARENT_READ_FAILED = 29,
    PARENT_SET_FAILED = 30,
    METER_FUOTA_IN_PROGRESS = 31,
    RF_FUOTA_IN_PROGRESS = 32
};

class FUOTA_REQ_STATUS
{
public:
    enum
    {
        /*.................FUOTA UPLOAD STATE STATUS INFO..........*/
        FUOTA_REQUEST_FAILED = 0,
        FUOTA_SUCCESS = 14,
        FUOAT_FAIL,

        SILENCE_PATH_TO_GATEWAY_NODE = 42,
        SILENCE_THE_TARGET_NODE,
        NETWORK_SILENCE,

        FIRMWARE_SECTOR_READ,
        FW_SECTOR_DIVIDE_TF_TO_TARGET_NODE,
        ERASE_FLASH_AREA,
        FW_IMAGE_TF_TO_TARGET_NODE,
        FW_IMAGE_ENDOF_PAGETF_STATUS,
        NEWLY_LOADED_FW_IMAGE_CRC_CALCULATE,
        NEWLY_LAODED_FWIMAGE_SECTOR_FRAME_STATUS,
        FIRMWARE_ACTIVATE_IMAGE_STATUS,
        SEND_FIRMWARE_ACTIVATE_CMD,
        READ_AND_COMPARE_FIRMWARE_VERSION,

        NETWORK_UNSILENCE,
        UNSILENCE_GATEWAY_NODE,
        PMESH_FUOTADONE_DISABLE_FUOTA_4_GATEWAY,
        GATEWAY_PATH_SILENCE_DISABLE_4_FUOTA,
        GATEWAY_ROLLBACKING_TO_NORMAL_COMM_MODE = 53,
        FIRMWARE_RESP_MISMATCH,

        FUOTA_PAGE_RETRY_STATUS,
        FUOTA_FILE_NOT_FOUND,
        FUOTA_FILE_SIZE_ZERO,
        FUOTA_FILE_SIZE_MISMATCH,
        FUOTA_FILE_READ_ERROR,
        FUOTA_FILE_OPEN_ERROR,
        FUOTA_FILE_CLOSE_ERROR,
        FUOTA_FILE_READ_SUCCESS,
        FUOTA_FILE_WRITE_SUCCESS,
        FUOTA_FILE_WRITE_ERROR,
        FUOTA_SESSION_INITIATED,
        FUOTA_SESSION_COMPLETED,
        FUOTA_SESSION_FAILED,
        FUOTA_SESSION_ABORTED,
        FUOTA_PATH_SILENCE_DISABLE_FAILED,
        FUOTA_PATH_SILENCE_DISABLE_DONE,
        METER_FUOTA_FIRMWARE_READ_FAILED,
        METER_FWREAD_DONE_ENTERINTO_TARGET_ENABLE,
        FUOTA_PATH_SILENCE_BEGIN,
        GATEWAY_NOT_RESPONDING_READ,
        GATEWAY_NOT_RESPONDING_WRITE,
        COMMAND_RESP_TIMEOUT,

        /*.................FUOTA UPLOAD STATE STATUS INFO..........*/
    };
};

typedef enum
{
    e_success_0 = 0,
    e_success_1,
    e_success_2, // resp timeout
    e_success_3, // command in prog
    e_success_4,
    e_waiting,
    e_failure = -1,
    e_not_found = -2,
    YES = 1,
    NO,
    e_pending_wait = -99

} status;

struct LastSectorStatus
{
    int page;
    int subpage;
    bool valid;
    LastSectorStatus() : page(0), subpage(0), valid(false) {}
};

struct OndemandFuotaDetails
{
    uint8_t gateway_id[16];
    uint8_t target_mac[16];
    uint8_t hop_count;
    uint8_t path[128];
    uint8_t previous_fw_version[128];
    uint8_t new_fw_version[128];
};

struct FuotaDetails
{
    uint8_t gateway_id[8];
    uint8_t target_mac[8];
    uint8_t hop_count;
    uint8_t path[128];
    uint8_t previous_fw_version[128];
    uint8_t new_fw_version[128];
};

typedef struct fuota_route_path_details
{
    unsigned char paths[32][4]; // Each path is a 4-byte MAC
    unsigned char hop_count;
} router_path_t;

// appnd common header
#pragma pack(1)
struct common_header
{
    unsigned char pkt_length; // Includes the header as well
    unsigned char flags;
    unsigned char panid[4];
};
#pragma pack()

#pragma pack(1)
struct data_query_header
{
    unsigned char source_address[4];
    unsigned char router_index;
    unsigned char num_routers;
    unsigned char addr_array[1]; /* Variable size array of 4 byte routers*/
};
#pragma pack()

typedef struct pmesh_path_details
{
    unsigned char paths[128];
    unsigned char hop_count;

} path_details;

#pragma pack(1)
struct gateway_details
{
    vector<struct meter_vital_info *> *meter_list;
    short int total_meter_under_gatway;
    unsigned char Firmware_version_read[120];
    unsigned char Old_Fw_version_read[120];
};
#pragma pack()

#pragma pack(1)
struct meter_vital_info
{
    unsigned char meter_mac_address[8];
    unsigned char meter_serial_number[8];
    unsigned char route_path[100];
    unsigned char hop_count;
    int count;
    int download_data_sts;
    unsigned char panid[4];
    unsigned char serial_no[16];
    bool panid_serial_loaded;
};
#pragma pack()

struct fuota_session_t
{
    std::string firmware_path;
    std::string file;
    FILE *file_ptr;
    long firmware_size;
    int flash_page_count;
    int flash_subpage_count;
    int header_len;
    int max_payload_size;

    void reset() { *this = fuota_session_t{}; } // ✅ clears all members safely
};

struct alternate_paths
{
    unsigned char paths[256]; // in future it should be link list
    unsigned char hop_count;
};

typedef struct on_deman_request_rf
{
    char meter_serialnumber[9];
    char gateway_id[17];
    unsigned char no_alternate_path;
    unsigned char paths_track_index;
    struct alternate_paths paths_index[MAXI_PATHS];
    unsigned int data_type;
    unsigned char cmd[128];
    unsigned char cmd_len;
    int ping_id;
    int no_of_ping;
    int ping_duration;
} rf_request_details;

// typedef struct condemandrequest
// {
//     unsigned char nic_type; // 0-Gateway,1-Router
//     union
//     {
//         rf_request_details *rf_ondemand_ptr;
//     };
// } condemandrequest;

// 13012026
struct gateway_route_entry
{
    uint8_t target_mac[8];
    router_path_t route;
};

// Response failure types for target node silence validation
enum class ResponseFailureType
{
    NONE = 0,              // No failure
    NO_RESPONSE = 1,       // Socket timeout - no data received
    DEVICE_TIMEOUT = 2,    // Device sent error code 0x06 (timeout)
    DELAYED_RESPONSE = 3,  // Response arrived after timeout threshold
    VALIDATION_FAILED = 4, // Wrong MAC, packet type, or length error (renamed to avoid INVALID_RESPONSE macro)
    UNKNOWN = 5            // Other failure
};

// Target node silence response state counters
struct TargetNodeSilenceResponseState
{
    int device_timeout_count = 0;   // Retries for device timeout (error 0x06)
    int delayed_response_count = 0; // Retries for delayed/slow responses
    int invalid_response_count = 0; // Retries for invalid responses (MAC/type/len)
    int no_response_count = 0;      // Retries for no response (socket timeout)
    int max_retries_per_state = 3;  // Max retries per response state type
};

// Per-response-type failure tracking: each response failure type counts independently
struct ResponseTypeFailureTracking
{
    int poll_timeout_count = 0;                    // Socket poll timeout (no data received)
    int device_timeout_count = 0;                  // Device error 0x06 (mesh timeout)
    int in_progress_count = 0;                     // Device error 0x07 (cmd in progress, wait 12s)
    int invalid_response_count = 0;                // Packet type/MAC/CRC validation failure
    int delayed_response_count = 0;                // Response arrived after retry threshold
    int no_response_count = 0;                     // No response (implicit from poll timeout)
    static constexpr int MAX_RETRIES_PER_TYPE = 3; // Max retries per response type

    // Reset all counters when moving to next state
    void reset()
    {
        poll_timeout_count = 0;
        device_timeout_count = 0;
        in_progress_count = 0;
        invalid_response_count = 0;
        delayed_response_count = 0;
        no_response_count = 0;
    }

    // Check if any response type has exhausted retries
    bool is_any_type_exhausted() const
    {
        return poll_timeout_count >= MAX_RETRIES_PER_TYPE ||
               device_timeout_count >= MAX_RETRIES_PER_TYPE ||
               in_progress_count >= MAX_RETRIES_PER_TYPE ||
               invalid_response_count >= MAX_RETRIES_PER_TYPE ||
               delayed_response_count >= MAX_RETRIES_PER_TYPE ||
               no_response_count >= MAX_RETRIES_PER_TYPE;
    }
};

struct Fuota_retry_contex
{
    int retry_count = 0;           // Current primary retry count (0-3)
    int max_retries = 3;           // Max primary retries before disconnect
    int alternate_retry = 0;       // Reserved for future use
    int alternate_maxcnt = 3;      // Reserved for future use
    int alternate_route_retry = 0; // Reserved for future use
    bool is_using_alternate = false;

    // Track already tried alternate paths to avoid reusing the same route
    std::vector<std::vector<uint8_t>> alternate_route_keys;

    // Per-response-type failure tracking (independent counters for each failure type)
    ResponseTypeFailureTracking response_failure_tracking;

    // Target node silence response state tracking (legacy, kept for compatibility)
    TargetNodeSilenceResponseState silence_response_state;
};

// ===== MULTI-GROUP REQUEST CONTEXT FIX (25022026) =====
// Per-request context to prevent request ID cross-contamination
// when multiple groups of FUOTA requests arrive simultaneously
#pragma pack(1)
struct FuotaRequestContext
{
    int request_id = -1;
    unsigned int fuota_state = 0; // FUOTA_MODE::OPEN_FILE (0) - will be initialized properly
    std::string firmware_file;
    std::string firmware_path;
    unsigned char target_mac[4] = {0};
    int hop_count = 0;
    Fuota_retry_contex retry_context;
    int fuota_retry_count = 0;
    // Immediate disconnect retry counter for this request (per execution burst)
    int disconnect_retry_count = 0;
    int requeue_count = 0;
    bool processed_in_current_cycle;

    int last_seen_cycle = 0; // Last retry cycle this request was attempted in
    int cycle_attempts = 0;  // Number of distinct retry cycles attempted

    bool waiting_for_response = false;
    bool use_alternate_route = false;

    // Timestamp for tracking when request was activated
    std::chrono::system_clock::time_point activation_time;

    FuotaRequestContext()
        : request_id(-1), fuota_state(0), // FUOTA_MODE::OPEN_FILE
          hop_count(0), fuota_retry_count(0),
          waiting_for_response(false), use_alternate_route(false)
    {
        memset(target_mac, 0, 4);
        activation_time = std::chrono::system_clock::now();
    }
};
#pragma pack()
// ========================================================

//=============Amith KN (30-06-26)====================//
struct PendingActivationRequest
{
    int request_id;
    std::vector<std::string> parts;
    int hop_count;
};
//====================================================//

class FUOTA_MODE
{
public:
    enum
    {
        FUOTA_UPDATE,
        FUOTA_DISABLE
    };
};

class FUOTA_STATE
{
public:
    enum
    {
        OPEN_FILE = 0,
        PARENT_READ_TARGET_NODE = 1,
        PARENT_SET_TARGET_NODE = 2,
        GATEWAY_PATH_SILENCE = 3,
        TARGET_NODE_SILENCE = 4,
        NETWORK_SILENCE = 5,
        KEY_COMMAND = 6,
        HOP_PARENT_READ = 7,
        SECTOR_READ = 8,
        FWIMAGE_OF_SECTOR_COUNT = 9,
        ERASE_FLASH = 10,
        FW_IMAGE_TRANSFER = 11,
        LAST_UPDATE_FWIMAGE_OF_SECTORCOUNT = 12,
        FW_IMAGE_ENDOF_PAGE_TRANSFER = 13,
        NEW_FWIMAGE_CRC_CALCULATE = 14,
        ACTIVATE_NEW_FWIMAGE = 15,
        SEND_ACTIVATE_CMD = 16,
        READ_AND_COMPARE_FW_VERSION = 17,
        NETWORK_UNSILENCE = 18,
        TARGET_NODE_UNSILENCE = 19,
        GATEWAY_PATH_UNSILENCE = 20,
        ROLLBACK_TO_NORMAL_COMM_MODE = 21,
        IDLE = 22,
        ENTIRE_NETWORK_SILENCE = 23,
    };
};

class PATH_SILENCE_STATE
{
public:
    enum
    {
        AT_FUOTA_ENABLE = 0,
        // AT_FUOTA_MODE_ENTRY,
        // AT_ENABLE_FLASHSAVE,
        // AT_ENABLE_FLASHEXIT
    };
};

class PATH_UNSILENCE_STATE
{
public:
    enum
    {
        AT_FUOTA_DISABLE = 0,
        // AT_FUOTA_MODE_ENTRY_DISABLE,
        // AT_DISABLE_FLASHSAVE,
        // AT_DISABLE_FLASHEXIT
    };
};

enum class FuotaTimeoutResult
{
    RETRY_SAME_ROUTE,
    RETRY_ALTERNATE_ROUTE,
    NEXT_FROM_QUEUE,
    TERMINATE,
    DISCONNECT
};

class FuotaStatus
{
public:
    enum Type
    {
        FUOTA_SUCCESS = 0,
        FUOTA_RETRY,
        FUOTA_JUMP,
        FUOTA_ABORT,
        FUOTA_LASTSECTOR_PAGE_MISMATCH_ABORT,
        FUOTA_LASTSECTOR_SUBPAGE_MISMATCH_ABORT,
        FUOTA_INVALID,
        FUOTA_EXIT,
    };
};

class FuotaProgStatus
{
public:
    enum
    {
        FILENOT_FOUND = 0,
        FILE_OPEN_FAILED = 1,
        FILE_SIZE_NULL = 2,
        WRITE_FAILED = 3,
        READ_FAILED = 4,
        REQUERST_QUEUED = 5,
        NETWORK_SILENCE = 6,
        SECTOR_SIZE = 7,
        SEND_FIRMWAREINFO = 8,
        INTIMATE_FW_SIZE = 9,
        ERASEFLASH = 10,
        IMAGE_TRANSFER = 11,
        GET_P_SUB_PAGE_COUNT = 12,
        ENDOF_IMAGE_TF = 13,
        VERIFYIMAGE = 14,
        ACTIVATE_IMAGE = 15,
        WAITING_OF_ACTIVATE_STS = 16,
        GET_ACTIVATE_STS = 17,
        READ_FW_TARGET_NODE = 18,
        SILENCE_TARGET_NODE = 19,
        NETWORK_UNSILENCE = 20,
        FUOTA_SUCCESS = 21,
        RETRY_VIA_AP = 22,
        GATEWAY_DISCONNECTED = 23,
        RESUME_REQUEST = 24,
        RESUME_REQUEST_FAILED = 25,
        FUOTA_FAILED = 26,
        SUBPAGE_PAGE_MISMATCH = 27,
        REQUEST_CANCELLED = 28,
        PARENT_READ_FAILED = 29,
        PARENT_SET_FAILED = 30,
        METER_FUOTA_IN_PROGRESS = 31,
        RF_FUOTA_IN_PROGRESS = 32,
        RE_ENQUEUE_REQUEST = 33,
    };
};

struct StepStat
{
    int total = 0;
    int success = 0;
};
/*
 * Target node details and path info for FUOTA operations
 */
#pragma pack(push, 1)
struct Targetrouter_path_t
{
    uint8_t route_index;
    uint8_t hop_count;
    uint8_t paths[MAX_ROUTE_HOPS][4];
};
#pragma pack(pop)

struct TargetRouteContext
{
    uint8_t src_addr[4];
    uint8_t pan_id[4];
    Targetrouter_path_t route;
};

struct header_struct
{
    uint8_t start_byte;
    uint8_t length;
    uint8_t cmd_type;
    uint8_t panid[4];
    uint8_t src_addr[4];
    uint8_t router_index;
    uint8_t no_of_routers;
    uint8_t data[];
};

/*=======================(Added by Amith KN)===============================*/
enum class SilenceResult
{
    SILENCED,  // SUCCESS received
    RETRY,     // INVALID_RESPONSE / COMMAND_IN_PROGRESS — keep waiting
    NEXT_PATH, // TIMEOUT exhausted — try alternate path
    DONE       // POLL_TIMEOUT / PMESH_ERROR / send fail — give up this node
};
/*=======================================================================*/

// Detailed result codes returned by wait_for_socket_response()
enum class WaitForSocketResult
{
    WSR_SUCCESS = 0,
    WSR_POLL_TIMEOUT,
    WSR_DEVICE_TIMEOUT,
    WSR_IN_PROGRESS_EXHAUSTED,
    WSR_INVALID_RESPONSE,
    WSR_SELECT_ERROR,
    WSR_RECV_ERROR,
    WSR_NO_RESPONSE
};

/*..........................................................*/

class Fuota
{
private:
    Client &client; // reference, NOT pointer
    static constexpr int MAX_NODE_RETRIES = 3;
    static constexpr float MIN_SUCCESS_PERCENT = 70.0f;

public:
    Fuota(Client &client);
    virtual ~Fuota();
    FILE *fouta_read_fd = NULL;
    std::string firmware_path;
    std::string firmware_file;
    std::string dcu_folder;
    std::string fullpath;
    std::vector<uint8_t> cmd_bytes;
    std::vector<gateway_details> node_list; // all meters under this gateway
    std::atomic<bool> thread_run{true};
    /*================ RF Fuota Failed request's enqueue ==============*/
    std::queue<std::vector<uint8_t>> failed_request_queue;
    bool requeue_on_failure = false; // Flag to control whether failed requests should be requeued for retry
    /* =================================================================*/

    // ================ For METER FUOTA(added by Amith KN) ============================//
    std::string filepath;
    std::string pan_source_addr;                                                                                               // to store pan source address of FUOTA request for validating response packets
    std::string meter_target_mac;                                                                                              // to store target mac address of FUOTA request for validating response packets
    std::string dest_addr;                                                                                                     // to store destination address for FUOTA response packets (could be gateway or alternate path next hop)
    uint8_t Meter_hop_count = 0;                                                                                               // to store hop count for FUOTA response packets
    uint8_t Meter_fuota_completed = 0;                                                                                         // flag to indicate meter FUOTA completion status
    std::vector<std::pair<std::string, int>> silenced_nodes;                                                                   // {mac, hop_count}
    std::string route_string;                                                                                                  // to store route string for logging and validation (added by Amith KN)
    unsigned char Internal_FW_read[14] = {0x2B, 0x0D, 0x00, 0x0F, 0x00, 0x01, 0x02, 0x01, 0x00, 0x00, 0x02, 0x00, 0xFF, 0x4C}; // to read internal FW version of meter (added by Amith KN)
    int meter_max_sub_page_count = 0;

    uint8_t key_command[50] = {0}; // to store the key command for meter FUOTA (added by Amith KN)
    int key_command_length = 0;    // to store the length of key command (added by Amith KN)
    //================================================================================//

    std::vector<uint8_t> odmfuota_cmd;
    struct timeval startTime;
    struct data_query_header *req_header;
    Fuota_retry_contex cntx;
    bool cntx_active = false;
    struct timespec start_time;

    std::unique_ptr<alternate_path_info> alternatepaths = nullptr;
    int alternate_hop_count = -1;
    unsigned char alternate_path[128] = {0};
    int current_alternate_path_index = -1;
    path_details router_path;
    struct gateway_details *gate_node;
    struct fuota_session_t session;
    // condemandrequest *ondemand_request;
    std::vector<struct route_entry *> *gateway_route_info;

    /*.........target node path info...........*/
    TargetRouteContext current_target_route;
    std::mutex target_route_mutex;
    size_t client_tx_len = 0;
    bool route_from_post_dequeue = false;
    unsigned char requested_target_mac[8] = {0};
    uint8_t addr_check_buffer[4] = {0}; // Buffer to hold source address for validation in FUOTA response

    //............Resume fuota ...........//
    bool resume_fuota_flag = false;
    bool resume_post_initiation = false;
    bool rfdevicetimeout_resume = false;
    std::string resume_file_name;
    std::string resume_fwpath;
    unsigned char resumed_target_mac[20] = {0};
    unsigned char requested_target_device[4] = {0};
    unsigned char ondemand_mac_addr[8] = {0};

    // retry upon no response
    int fuota_retry_count = 0;
    static constexpr int MAX_FUOTA_RETRIES = 3;
    static constexpr int MAX_REQUEUE_ATTEMPTS = 3;
    static constexpr int FUOTA_TIMEOUT_SEC = 12;
    bool waiting_for_response = false;
    bool enable_targetnode_unsilence = false;

    // Pending terminal completion reported via status updates; FSM should dequeue/process next
    std::atomic<bool> pending_terminal_complete{false};
    std::atomic<int> pending_terminal_request_id{-1};
    // Mutex to serialize FUOTA completion handling to avoid overlapping dequeues/sends
    std::mutex fuota_completion_mutex;

    // ===== MULTI-GROUP REQUEST CONTEXT MANAGEMENT (25022026) =====
    // Map to track all active request contexts keyed by request_id
    std::unordered_map<int, FuotaRequestContext> active_requests;
    std::mutex active_requests_mutex;

    /*---------------- locking the request context ------------*/
    // Persist requeue counts across context recreation so repeated re-enqueues
    // do not reset the counter when a context is cleaned up and later
    // recreated. Keyed by request_id.
    std::unordered_map<int, int> requeue_history;
    std::mutex requeue_history_mutex;

    // ID of the request currently being processed
    std::atomic<int> current_active_request_id{-1};

    // Global cycle tracking for retry ring detection
    int current_cycle_id = 0; // 0 means no cycle started yet; cycles begin at 1
    static constexpr int MAX_RETRY_CYCLES = 3;
    std::unordered_set<int> cycle_pending_request_ids;

    // Maximum active requests to prevent unbounded memory growth
    static constexpr int MAX_ACTIVE_REQUESTS = 10;

    // Utility method to get current request context
    FuotaRequestContext *get_current_request_context();

    // Utility method to create new request context
    FuotaRequestContext *create_request_context(int request_id);

    // Last detailed result from the most recent wait_for_socket_response() call
    WaitForSocketResult last_wait_result = WaitForSocketResult::WSR_NO_RESPONSE;

    // for alternat path store for rf fuota
    struct AlternatePath
    {
        int hop_count;
        std::vector<uint8_t> path_bytes;
    };
    std::vector<AlternatePath> alternate_paths;
    int primary_hop_count = 0;

    /*====================================================================
    ================== Resume from lastleft fileposition=================*/
    bool resume_from_lastleft = false;
    long saved_position;
    /*
     *..................FUOTA Related commands.................
     */
    unsigned char image_tf_command[128];
    unsigned char image_transfer[7] = {0x2F, 0x06, 0x06, 0x01, 0x00, 0x00, 0x00}; // image transfer
    unsigned char rf_fuota_expected_resp_header[30] = {0x2D, 0x08, 0x07, 0x01};   // for rf fuota
    unsigned char read_rf_fw[6] = {0x2B, 0x05, 0x02, 0x00, 0x00, 0x0F};
    unsigned char rf_internal_fw[3] = {0x00, 0x49, 0x46};

    unsigned char fuota_enable[3] = {0x03, 0x9B, 0x01};
    unsigned char fuota_enable_resp[2] = {0x9B, 0x00};

    unsigned char fuota_updatemode[3] = {0x01, 0x9D, 0x01};
    unsigned char fuota_updatemode_resp[2] = {0x9B, 0x00};

    unsigned char fuota_disable_cmd[3] = {0x03, 0x9B, 0x00};
    unsigned char fuota_disable_resp[2] = {0x9B, 0x00};

    unsigned char fuota_modeentry_disable_cmd[3] = {0x01, 0x9D, 0x00};
    unsigned char fuota_mode_entrydisable_resp[2] = {0x9D, 0x00};

    unsigned char flash_write[2] = {0x00, 0x02};
    unsigned char flashwrite_resp[2] = {0x02, 0x00};

    unsigned char flash_exit[2] = {0x00, 0x01};
    unsigned char flashexit_resp[2] = {0x01, 0x00};

    unsigned char sector_read[4] = {0x2F, 0x03, 0x00, 0x32}; // sector read command
    unsigned char getsector_resp[6] = {0x2D, 0x05, 0x01, 0x10, 0x00, 0x43};

    unsigned char initiate_fw_info[12] = {0x2F, 0x0B, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    unsigned char sectorcount_resp[5] = {0x2D, 0x04, 0x03, 0x00, 0x34}; // 2D 04 03 00 34

    unsigned char Erase_flash_area[5] = {0x2F, 0x04, 0x04, 0x01, 0x38};    // erase block
    unsigned char eraseblk_resp[6] = {0x2D, 0x05, 0x05, 0x01, 0x00, 0x38}; // 2D 05 05 01 00 38

    unsigned char Endof_image_transfer[5] = {0x2F, 0x04, 0x08, 0x01, 0x3C};     // endof image transfer 2F 04 08 01 3C
    unsigned char Verify_image[7] = {0x2F, 0x06, 0x0A, 0x01, 0x00, 0x00, 0x00}; // verify image
    unsigned char verifyimg_response[6] = {0x2D, 0x05, 0x0B, 0x01, 0x00, 0x3E};

    unsigned char lastsector_page_read[5] = {0x2F, 0x04, 0x0C, 0x01, 0x40}; // lastupdate of f/w sector pgcount
    unsigned char activate_read[5] = {0x2F, 0x04, 0x0E, 0x01, 0x42};        // activate image
    unsigned char activate_status_read[5] = {0x2F, 0x04, 0x10, 0x01, 0x44}; // 2F 04 10 01 44

    /*===========================METER FUOTA ===================================*/
    unsigned char meter_initiate_fw_info[12] = {0x2F, 0x0B, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    unsigned char meter_Erase_flash_area[5] = {0x2F, 0x04, 0x04, 0x03, 0x3A};         // erase block
    unsigned char meter_Endof_image_transfer[5] = {0x2F, 0x04, 0x08, 0x03, 0x3E};     // endof image transfer
    unsigned char meter_Verify_image[7] = {0x2F, 0x06, 0x0A, 0x03, 0x00, 0x00, 0x00}; // verify image
    unsigned char meter_activate_read[5] = {0x2F, 0x04, 0x0E, 0x03, 0x44};            // activate image
    unsigned char meter_activate_status_read[5] = {0x2F, 0x04, 0x10, 0x03, 0x46};
    unsigned char meter_image_transfer[7] = {0x2F, 0x06, 0x06, 0x03, 0x00, 0x00, 0x00}; // image transfer
    unsigned char meter_image_tf_command[128];
    unsigned char meter_lastsector_page_read[5] = {0x2F, 0x04, 0x0C, 0x03, 0x42}; // lastupdate of f/w sector pgcount
    /*
     *.............FUOTA Related Members.................
     */
    unsigned char client_tx_buffer[1024] = {0};
    unsigned char client_rx_buffer[8192] = {0};
    unsigned char client_query_buffer[86500] = {0};
    unsigned char nodeinfo_tx[1024] = {0};

    char serial_no[16] = {0};
    int fuota_resp_status;

    bool use_alternate_fuota_route = false;
    bool use_alternate_fuotaroute_disable = false;

    unsigned int ondemand_fuota_state;
    unsigned int fuota_gateway_silence_state = 0;
    unsigned int fuota_targetnode_silence_state = 0;
    unsigned int fuota_targetnode_Unsilence_state;
    unsigned int fuota_gateway_Unsilence_state;
    unsigned int network_silence_state;
    unsigned int network_Unsilence_state;
    unsigned char current_fuota_target_mac[8] = {0};
    unsigned char *current_fuota_command; // current_command
    unsigned int fuotadownload_mode;
    unsigned char current_fuota_route[sizeof(router_path_t)];
    unsigned char ond_mac[8] = {0};
    unsigned int silence_retrycount;
    unsigned int ondemand_request_id;
    unsigned int fuota_download_type;

    std::string latest_firmware_path;
    unsigned int total_firmwaresize;
    unsigned int sector_value = 0;
    unsigned char flash_sub_page;
    unsigned short int flash_page;

    bool rf_fuota_crc_calculated = false;
    unsigned short rf_fuota_crc_value = 0;
    unsigned short int crc_tab16[256];
    uint16_t crc = 0;
    unsigned short int CRC = 0x0000;

    unsigned char FUOTA_Resp_Header_Len;
    unsigned char FUOTA_Cmd_Header_Len;
    unsigned char command_length, response_length;
    unsigned char fuota_imagetf_retry_count, fuota_maxretry;
    int fuotaimagetf_alternate_count = 0;
    bool using_alternate_path = false;
    uint8_t BASE_HDR_LEN = 0;

    // ===== MULTI-GROUP FIX (11022026) =====
    // Track poll timeout vs device response errors separately
    int fuota_poll_timeout_count = 0;         // Count of [POLL_TIMEOUT] only (no data within 12s)
    bool last_error_was_poll_timeout = false; // Flag: was last error a poll timeout?
    // =======================================

    // ===== DEVICE RESPONSE ERROR SEPARATION (13022026) =====
    // Separate retry counters for different error types
    int device_timeout_retry_count = 0;    // Count of 0x06 (device timeout) errors
    int device_inprogress_retry_count = 0; // Count of 0x07 (device in-progress) errors
    int device_timeout_max_retries = 3;    // Max retries for 0x06 errors
    int device_inprogress_max_retries = 3; // Max retries for 0x07 errors
    // ======================================================

    // ===== LASTSECTOR READ FAILURE TRACKING (06052026) =====
    // Track consecutive failed attempts to read lastsector page status
    // When page/subpage mismatch occurs and read fails 3 times, exit FUOTA
    int lastsector_read_failure_count = 0;                 // Count of consecutive failed lastsector reads
    static constexpr int MAX_LASTSECTOR_READ_FAILURES = 1; // after 3 internal retries failed for one Max failed attempts before exiting FUOTA
    // Flag set when lastsector read path invoked FUOTA completion (terminal abort)
    bool lastsector_triggered_fuota_abort = false;
    // ===== PAGE/SUBPAGE MISMATCH FAILURE TRACKING (07052026) =====
    // Stop FUOTA after repeated page/subpage mismatch recovery attempts
    int lastsector_page_mismatch_count = 0;
    static constexpr int MAX_LASTSECTOR_MISMATCHES = 3;

    unsigned int page_count;
    unsigned char subpage_count = 0;
    bool is_rf_skip = 0;
    unsigned int no_of_bytes_read_file;
    unsigned int no_of_bytes_read_serial;
    unsigned char ffile_rxdata[128] = {0};
    unsigned char fuota_rbuf[130] = {0};
    unsigned char temp_expect_buf[64] = {0};
    uint16_t payload_len = 0;

    //......................... ONDEMAND REQUEST VARIABLES
    unsigned int ondemand_data_download_completed;
    unsigned int prev_download_mode;
    unsigned int prev_client_current_state;
    unsigned int prev_dcu_comm_state;
    unsigned int prev_pmesh_download_data_type;
    unsigned int pmesh_download_data_type;
    unsigned char dcu_short_addr[4] = {0};
    unsigned char panid[4] = {0};
    //...................................................
    uint8_t last_payload[256];
    uint16_t last_payload_len = 0;

    /*---------------------------------------------------------------*/
    // Last hop-count used when the most recent FUOTA frame was sent.
    // Use this as authoritative value for timeout/retry decisions because
    // the transient `client_tx_buffer`/`client_tx_len` may be modified
    // by other paths before the timeout handler runs.
    int last_sent_hop_count = 0;

    /*
     *.......................RF FUOTA Function ProtoTypes.........
     */

    // Immediate disconnect retry helpers (per-request)
    int increment_disconnect_retry_count(int request_id);
    void reset_disconnect_retry_count(int request_id);
    int get_disconnect_retry_count(int request_id);

    // Select the next alternate path for retry, with a 3-attempt budget per path.
    bool select_next_alternate_route_for_retry();

    // Utility method to switch active request
    bool switch_to_request(int new_request_id);

    // Clear per-request runtime state before starting a fresh request or resuming another one
    void reset_request_runtime_state();

    // Retry cycle tracking helpers
    void begin_retry_cycle();
    void populate_cycle_pending_requests();
    void mark_request_seen_in_cycle(int request_id);

    // Utility method to cleanup request context.
    // By default, preserve any persisted requeue history so retry counts survive context switching.
    void cleanup_request_context(int request_id, bool preserve_requeue_history = true);

    // Re-enqueue the current FUOTA request for a later retry, up to two extra times.
    // request_id can be provided as a fallback when the active command bytes are unavailable.
    bool requeue_current_fuota_request_for_retry(int fallback_request_id = -1);

    // Determine whether there are other distinct pending FUOTA requests besides the given request.
    bool has_other_pending_requests(int current_request_id);

    // Centralized retry counter advancement. Pass true for primary path, false for alternate.
    void advance_retry_counter(bool primaryPath = true);

    // Return the effective hop count used by the most recently framed FUOTA TX buffer.
    // This prefers the actual transmitted frame over stale route state.
    int get_effective_route_hop_count();

    // Fill a router_path_t from the most recently framed FUOTA TX buffer when possible.
    // Falls back to the in-memory FUOTA route state if the frame does not expose route bytes.
    bool get_effective_route_info(router_path_t &out_route);

    /*---------------------------------------------------------------*/

    // Check if poll/no-response type exhaustion has been reached
    bool is_poll_or_no_response_exhausted() const;

    // Per-response-type failure tracking: increment counter for specific response type
    void track_response_failure(const std::string &failureType);

    // Check if any response type has exhausted its retries
    bool has_response_type_exhausted();

    // Reset response-type failure tracking for new state
    void reset_response_failure_tracking();

    void delete_meter_list(void);
    void print_alternate_paths();
    void store_alternate_path(const std::string &hop_part);
    void process_fuota_queue();
    void handle_fuota_completion();
    void open_requested_firmware(const std::string &base_dir, const std::string &requested_filename, std::string &out_filepath);
    bool wait_after_flash(int wait_sec, std::atomic<bool> &thread_run);
    bool parse_and_update_fuota_request(const std::string &cmd);

    void insert_alternate_path(const unsigned char *mac_address, const unsigned char *route_path_full, unsigned char hop_count, size_t route_path_full_len);
    LastSectorStatus rffuota_read_lastsector_page_and_subpage_status();

    //...............Primary path functions for FUOTA..................//
    int frame_pmesh_ota_cmd_header(unsigned char packet_type, unsigned char *cmd_data, int cmd_len);
    int client_get_time(char *time_str);
    void target_node_mac_address();

    //..............Utility Functions for FUOTA..................//
    // std::string get_latest_firmware_file(std::string &directory_path);
    std::string get_app_base_path();

    void set_latest_firmware_path(const std::string &path);
    int dynamic_fuota_calculate();
    int resume_dynamicfuotacalculate();
    int calculate_dynamic_header_len(uint8_t router_path_count);
    long get_fw_size(const std::string &file_path);
    unsigned int get_max_page_count(long fw_size);
    int get_max_payload_size(int header_len);
    int get_max_sub_page_count(int header_len);
    int get_min_payload_size(int header_len);

    //..............primary path function for target node..........//
    int frame_pmesh_fuota_cmd_header_for_target_node(unsigned char packet_type, unsigned char *cmd_data, int cmd_len, unsigned char *target_mac, router_path_t *target_route);
    //-----------------------testing alternate path fuota framing header for target node 14012026-------------
    int frame_pmesh_fuota_cmd_header_for_target_node_direct(unsigned char packet_type, unsigned char *cmd_data, int cmd_len, unsigned char *target_mac, router_path_t *target_route);
    //---------------For network silence & unsilience framing header
    int frame_fuota_cmdheader_for_network(unsigned char packet_type, unsigned char *cmd_data, int cmd_len, unsigned char *target_mac, router_path_t *target_route);

    int cansend_fuota_next_command();
    int build_and_store_fuota_cmd();
    int prepare_gateway_silence_cmd();
    int prepare_targetnode_silence_cmd();
    int prepare_silence_the_entire_network_for_fuota();

    /*---------- upon resume the last state before that jump to entire network silence --------*/
    int prepare_entire_networksilence();
    int process_rffuota_entire_network_silencesequence(unsigned char *ondemand_mac);
    /* ----------------------------------------------------------------------------------------*/
    int prepare_get_sector_read_for_target_node();
    int prepare_fwimage_of_sector_count_cmd();
    int prepare_flash_erase_command_to_target_node();

    void calculate_crc_for_target_node();
    uint16_t crc16_update(const uint8_t *data, uint32_t len, uint16_t crc);
    void init_crc16_tab(bool &crc_tab16_init, unsigned short int *crc_tab16);
    void ensure_crc_table();
    void reset_crc(unsigned short int &crc);

    uint8_t update_fuota_response_buff();
    uint8_t update_fuota_image_transfer_tx_buff();
    unsigned int fuota_uploading_process();

    unsigned char calculate_checksum(unsigned char input_buff[], unsigned short buff_len);
    int handle_fuota_post_read(int bytes_read);
    void fix_page_subpage_and_seek();

    int prepare_and_get_the_endof_image_transfer();
    int prepare_and_calculate_and_verify_crc_value();
    int prepare_and_get_the_firmware_activate_command();
    int prepare_and_get_the_firmware_activate_status_command();
    int prepare_to_read_the_firmware_version_for_comparision();
    int prepare_commands_to_Unsilence_the_network_for_fuota();
    int prepare_to_Unsilence_the_target_node();
    int prepare_to_Unsilence_the_gateway_node();
    int prepare_rollback_to_normal_state();

    int prepare_parent_read_target_node_cmd();
    int prepare_parent_set_target_node_cmd();
    void parent_readwrite_for_targetnode_at_rf_fuota_state_cleanup();

    //..............FUOTA SEQUENCE WRAPPER FUNCTIONS...........//
    int perform_fuota_sequence_with_paths(unsigned char *target_mac); // not using
    bool build_primary_route(unsigned char *target_mac);
    bool build_alternate_route(unsigned char *target_mac);
    bool fetch_and_copy_meter_list_from_db(std::vector<meter_vital_info> &out_meters);
    bool build_gateway_route_info_from_meters(const std::vector<meter_vital_info> &meters);
    std::vector<size_t> detect_leaf_nodes(const std::vector<meter_vital_info> &meters);
    std::vector<size_t> filter_out_on_demand(const std::vector<size_t> &leaf_indices, const std::vector<meter_vital_info> &meters, const unsigned char *ondemand_mac);
    bool send_fuota_enable_to_leaf(const meter_vital_info &leaf);
    void free_gateway_route_info();
    int write_fuota_sequnce_of_commands();
    int process_rffuota_enable_sequence_refactored(unsigned char *ondemand_mac);
    //.........................................................//

    //...............FUOTA Unsilence.................//
    int execute_fuota_sequence_for_unsilence_network();
    int process_rffuota_disable_sequence(unsigned char *ondemand_mac);
    bool send_fuota_disable_to_leaf_nodes(const meter_vital_info &leaf);
    void handle_unsilencefailure_fuotaCompletion_backtonormal();
    //...............................................//

    //..............Validate and Process of Fuota data............//

    bool validate_fuota_response_from_target(unsigned char *data, int len, uint8_t expected_pkt_type);
    bool is_delayed_fuota_packet_type(uint8_t pkt_type);
    int client_process_rf_fuota_data(unsigned char *data, int len);
    ResponseFailureType categorize_silence_response_failure(const uint8_t *response, int response_len, uint8_t expected_pkt_type, bool socket_timeout);
    int frame_a_retry_comamnd_for_pmesh_routine();
    int command_response_timeout_at_fuota();

    int update_client_tx_buffer_with_route(unsigned char *client_tx_buffer, const unsigned char *payload, int payload_len, unsigned char pkt_type);
    int comparision_of_firmware_from_meterdetails_and_from_latest_uploaded_firmware(unsigned char *data);
    FuotaTimeoutResult decide_timeout_action();
    bool prepare_alternate_route_retry(uint8_t *payload, uint16_t payload_len);
    void prepare_same_route_retry();

    void start_retry_context();
    void stop_retry_context();
    StepStat execute_silence_state_for_all_nodes(int state);
    //............................................................//

    // Helper function to get the correct route for target node from database
    void get_target_node_route(unsigned char *target_mac, router_path_t *out_route);

    bool compute_router_path(unsigned char *target_mac, router_path_t *out_path);
    bool wait_for_socket_response(int timeout_secs);
    int execute_fuotasequence_to_silence_network();
    int process_rffuota_enable_sequence(Fuota *pan_list_ptr, unsigned char *ondemand_mac);
    int execute_fuotasequence_to_silencenetwork(); // not using to decide silenceing nodes 70% then only fuota update else drop out the request
    //......................Resume Fuota.............................//
    int resume_rf_fuota_pending_state_process(unsigned char *dcuid, unsigned char *target_mac, int request_id, const std::string &resume_filepath, std::string &filename);
    int get_resumefuota_for_requestedfirmware_filepath(unsigned char *target_node, const std::string &path, int reqid);
    void start_fuota_response_timer(int timeout_sec);
    uint16_t build_image_tf_expected_rx(uint8_t *rx_exp, uint16_t base_resp_hdr_len, uint16_t page, uint8_t subpage, bool last_subpage);
    //.....................Fuota request progress updation................//
    int ondemand_fuota_update_status(int request_status, int error_code, int ondemand_request_id);

    // Persist minimal resume state to disk so FUOTA can resume after gateway reconnect
    void persist_fuota_resume_state(int ondemand_request_id);
    bool load_persisted_fuota_resume_state(int request_id);
    void build_expected_response_header();

    //-----------------alternate path at image transfer -----------------------//
    bool prepare_alternate_sameroute_retry(uint8_t *payload, uint16_t payload_len);
    bool build_alternateroute_image_transfer(unsigned char *target_mac, uint8_t router_count);
    bool extract_payload_from_tx(uint8_t *tx, uint16_t tx_len, uint8_t **payload, uint16_t *payload_len);

    int resume_rollback_fuota_after_gateway_reconnection();
    bool update_primary_route(const std::string &gateway_hex, const std::vector<uint8_t> &primary_path_vector, int hop_count);
    void build_targetnode_mesh_tx_frame(uint8_t pkt_type, const std::vector<uint8_t> &payload);
    void prepare_target_route_from_primary();
    bool post_fuota_update_route_from_path_string(const std::string &gateway_hex, const std::string &path_string);

    // Helper for validating target node silence response
    bool validate_target_node_silence_response(const uint8_t *response, const router_path_t *route, const uint8_t *requested_target_device);
    bool ensure_target_route_ready();
    void read_destination_from_tx_buffer(uint8_t *tx_buffer);
    int parent_read_for_targetnode_at_rf_fuota_state(uint8_t *buf, int &len);
    int parent_write_for_target_node_for_rf_fuota(uint8_t *buf, int &len, const uint8_t *payload, int payload_len);

    //===================================== Meter FUOTA==================================================================================
    void process_meter_fuota_queue();                                                                                                                                                   // (added by amith on 07032026)
    bool validate_file_path(int request_id);                                                                                                                                            // (added by amith on 07032026)
    void Store_packet_details(const std::vector<std::string> &parts);                                                                                                                   // (added by amith on 07032026)
    int handle_gateway_silence(uint8_t *buf, int len, int request_id);                                                                                                                  // (added by amith on 09032026)
    int build_prettymesh_packet(uint8_t *buf, uint8_t command, uint8_t type, std::string pan_source, uint8_t hop_count, std::string dest_mac, const uint8_t *payload, int payload_len); // (added by amith on 10032026)
    bool is_node_already_silenced(const std::string &mac);
    bool parse_hex_mac(const std::string &hex_mac, uint8_t *out_mac, size_t out_len = 8);
    int handle_target_and_network_silence(uint8_t *buf, int len, int request_id); // (added by amith on 11032026)
    SilenceResult send_silence_packet(uint8_t *buf, int &len, int request_id, const std::string &path, int hop_count, const char *node_label, const char *path_label);
    bool silence_node(uint8_t *buf, int &len, int request_id, const std::string &primary_path, const std::string &dest_short, bool fetch_alternates);
    int handle_sector_read(uint8_t *buf, int &len, int request_id);
    int unsilence_all_nodes(uint8_t *buf, int &len, int request_id);
    int calculate_page_subpage_count();
    int handle_FW_sector_count_read(uint8_t *buf, int len, int request_id);
    int handle_erase_flash(uint8_t *buf, int len, int request_id);
    int handle_FW_image_transfer(uint8_t *buf, int len, int request_id);
    int handle_endof_image_transfer(uint8_t *buf, int len, int request_id);
    int handle_FW_image_crc_calculate(uint8_t *buf, int len, int request_id);
    int handle_activate_new_FW_image(uint8_t *buf, int &len, int request_id);
    int handle_send_activate_cmd(uint8_t *buf, int len, int request_id);
    int handle_read_and_compare_FW_version(uint8_t *buf, int &len, int request_id);
    uint16_t calculate_crc(uint16_t crc, uint8_t byte);
    bool query_last_sector_page(uint8_t *buf, int &len, int hop_count, const std::string &dest_path, int &out_page, int &out_subpage);
    std::string extract_dest_path(const std::string &path, int hop_count);
    int handle_key_command(uint8_t *buf, int &len);
    int handle_hop_parent_read(uint8_t *buf, int &len);
    int send_parent_set_command(uint8_t *buf, int &len);
    void handle_meter_fuota_cancel();
    void map_status_to_state(int status);

    // ===== SESSION CHECKPOINT (added 13/07/26) =====
    // Returns true if the FUOTA FSM is mid-flight (i.e. a real resume is
    // possible). Must be safe to call from any thread.
    bool is_in_progress() const;

    // Serialise the current FUOTA state into cp. Read-only — must NOT mutate
    // the FSM, must NOT block on the meter socket. Caller holds locks.
    void snapshot(sc::FuotaCheckpoint &cp) const;

    // Restore FSM state from cp. Closes any open firmware file and re-opens
    // the one referenced by cp.firmware_path, seeks to cp.firmware_offset.
    // Returns false on I/O error (caller should fall back to fresh start).
    bool restore(const sc::FuotaCheckpoint &cp);

    // Per-FUOTA-state stale window, in milliseconds. Centralised here so
    // Client::on_reconnect() does not need to know the FSM details.
    static int64_t stale_window_ms_for_state(int fuota_state);

    bool is_meter_fuota_in_progress() const;
    std::vector<PendingActivationRequest> pending_meter_activations;
    bool meter_fuota_resuming = false;

    // Fuota.h
    void print_checkpoint_table(const sc::FuotaCheckpoint &cp, const char *tag) const;
};

#endif // __FUOTA_H__

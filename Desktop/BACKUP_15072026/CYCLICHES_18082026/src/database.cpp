#include "../inc/database.h"
#include "../inc/client.h"
#include "../inc/session_checkpoint.h"
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <system_error>

// Schema version for the checkpoint JSON. Increment when the structure changes.
static constexpr int CURRENT_SCHEMA_VERSION = sc::SCHEMA_VERSION;

MySqlDatabase::MySqlDatabase()
{
    std::cout << "MySqlDatabase constructor called" << std::endl;
    mysql_thread_init();
}

// Thread-local RAII guard: ensures mysql_thread_init() is called once per
// thread that touches the MySQL C API and is paired with mysql_thread_end().
// This avoids crashes when multiple threads (e.g., mosquitto callbacks)
// invoke database methods.

namespace
{
thread_local bool mysql_thread_initialized = false;

struct MysqlThreadGuard
{
    bool owner{false};
    MysqlThreadGuard()
    {
        if (!mysql_thread_initialized)
        {
            mysql_thread_init();
            mysql_thread_initialized = true;
            owner = true;
        }
    }
    ~MysqlThreadGuard()
    {
        if (owner)
        {
            mysql_thread_end();
            mysql_thread_initialized = false;
        }
    }
};
} // namespace

MySqlDatabase::~MySqlDatabase()
{
    std::cout << "MySqlDatabase destructor called" << std::endl;

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        if (this->mysql)
        {
            mysql_close(this->mysql);
            this->mysql = nullptr;
        }
    }
    std::cout << "MySqlDatabase destructor end" << std::endl;
    // mysql_thread_end();  // Removed: now handled per thread in MysqlThreadGuard
}

void MySqlDatabase::load_mysql_config_from_file(void)
{
    try
    {
        this->creds.host = Utility::readConfig<std::string>("MYSQL.connection.host");
        this->creds.port = Utility::readConfig<unsigned short>("MYSQL.connection.port");
        this->creds.database = Utility::readConfig<std::string>("MYSQL.credentials.database");
        this->creds.username = Utility::readConfig<std::string>("MYSQL.credentials.username");
        this->creds.password = Utility::readConfig<std::string>("MYSQL.credentials.password");
    }

    catch (const std::exception &e)
    {
        this->print_and_log("Error loading MySQL config: %s\n", e.what());
        this->print_and_log("Aborting MySQL connect due to invalid configuration.\n");
        return;
    }

    // Validate configuration values before attempting to connect
    if (this->creds.host.empty() || this->creds.port == 0)
    {
        this->print_and_log("Invalid MySQL configuration: host='%s' port=%d\n", this->creds.host.c_str(), this->creds.port);
        this->print_and_log("Aborting MySQL connect due to invalid host/port.\n");
        return;
    }

    this->print_and_log("mysql_port: %d\n", this->creds.port);
    this->print_and_log("mysql_server_ip_address: %s\n", this->creds.host.c_str());
    this->print_and_log("mysql_server_database_name: %s\n", this->creds.database.c_str());
    this->print_and_log("mysql_server_username: %s\n", this->creds.username.c_str());
    // Avoid printing passwords in logs

    this->connect_to_mysql();
}

bool MySqlDatabase::connect_to_mysql()
{
    MysqlThreadGuard guard;
    std::lock_guard<std::mutex> lock(this->mysql_mutex);
    this->print_and_log("Connecting to MySQL server at %s:%d ...\n", this->creds.host.c_str(), this->creds.port);

    if (this->mysql)
    {
        mysql_close(this->mysql);
    }

    this->mysql = mysql_init(nullptr);
    if (!this->mysql)
    {
        this->print_and_log("MySQL init failed\n");
        return false;
    }

    int value = 1;
    uint32_t timeout_val = 10;
    mysql_options(this->mysql, MYSQL_OPT_SSL_MODE, &value);
    mysql_options(this->mysql, MYSQL_OPT_CONNECT_TIMEOUT, &timeout_val);
    mysql_options(this->mysql, MYSQL_OPT_READ_TIMEOUT, &timeout_val);
    mysql_options(this->mysql, MYSQL_OPT_WRITE_TIMEOUT, &timeout_val);

    if (!mysql_real_connect(this->mysql, this->creds.host.c_str(), this->creds.username.c_str(), this->creds.password.c_str(), this->creds.database.c_str(), this->creds.port, nullptr, 0))
    {
        this->print_and_log("MySQL connection failed: %s\n", mysql_error(this->mysql));
        mysql_close(this->mysql);
        this->mysql = nullptr;
        return false;
    }

    this->print_and_log("MySQL connection established\n");
    return true;
}

bool MySqlDatabase::check_and_reconnect()
{
    int max_retries = 3;

    MysqlThreadGuard guard;

    // FIX (07032026): Hold lock from check through close to prevent race condition
    // Original bug: Lock released after mysql_ping() check, allowing another thread
    // to use/close mysql pointer before this thread could, causing use-after-free
    std::unique_lock<std::mutex> lock(this->mysql_mutex);
    bool need_reconnect = (!this->mysql || mysql_ping(this->mysql));

    if (need_reconnect)
    {
        this->print_and_log("MySQL connection lost. Attempting to reconnect...\n");

        for (int attempt = 1; attempt <= max_retries; attempt++)
        {
            this->print_and_log("Reconnection attempt %d of %d ...\n", attempt, max_retries);

            // Close while holding lock (atomic - no race condition)
            if (this->mysql)
            {
                mysql_close(this->mysql);
                this->mysql = nullptr;
            }

            // Release lock only during sleep to let other threads proceed
            lock.unlock();
            sleep(attempt);
            lock.lock();

            // Attempt reconnection (inline to avoid nested locks)
            this->print_and_log("Connecting to MySQL server at %s:%d ...\n", this->creds.host.c_str(), this->creds.port);

            this->mysql = mysql_init(nullptr);
            if (!this->mysql)
            {
                this->print_and_log("MySQL init failed\n");
                continue;
            }

            int value = 1;
            uint32_t timeout_val = 10;
            mysql_options(this->mysql, MYSQL_OPT_SSL_MODE, &value);
            mysql_options(this->mysql, MYSQL_OPT_CONNECT_TIMEOUT, &timeout_val);
            mysql_options(this->mysql, MYSQL_OPT_READ_TIMEOUT, &timeout_val);
            mysql_options(this->mysql, MYSQL_OPT_WRITE_TIMEOUT, &timeout_val);

            if (!mysql_real_connect(this->mysql, this->creds.host.c_str(),
                                    this->creds.username.c_str(), this->creds.password.c_str(),
                                    this->creds.database.c_str(), this->creds.port, nullptr, 0))
            {
                this->print_and_log("MySQL connection failed: %s\n", mysql_error(this->mysql));
                mysql_close(this->mysql);
                this->mysql = nullptr;
                continue;
            }

            this->print_and_log("Reconnection successful!\n");
            return true;
        }

        this->print_and_log("Max reconnection attempts reached. Giving up!\n");
        return false;
    }
    return true;
}

int MySqlDatabase::execute_query(char *query)
{
    this->print_and_log("Query: %s\n", query);
    MysqlThreadGuard guard;
#define ER_DUP_ENTRY 1062
    if (!check_and_reconnect())
    {
        this->print_and_log("MySQL not connected. Query cannot be executed.\n");
        return FAILURE;
    }

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        if (mysql_query(this->mysql, query) == 0)
        {
            this->print_and_log("Query executed successfully.\n");
            return SUCCESS;
        }

        uint32_t err = mysql_errno(this->mysql);
        this->print_and_log("Query failed (Error %u): %s\n", err, mysql_error(this->mysql));

        if (err == ER_DUP_ENTRY)
        {
            this->print_and_log("Duplicate entry (Error %u), skipping insert.\n", err);
            return SUCCESS; // define an enum or special code and handle it in caller
        }
        else if (err == CR_SERVER_LOST || err == CR_SERVER_GONE_ERROR)
        {
            this->print_and_log("Connection lost. Attempting to reconnect...\n");
        }
    }

    // If we get here and the error was server lost, try to reconnect and re-execute
    if (check_and_reconnect())
    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        if (mysql_query(this->mysql, query) == 0)
        {
            this->print_and_log("Query re-executed successfully after reconnect.\n");
            return SUCCESS;
        }
    }

    this->print_and_log("Reconnection or re-execution failed.\n");
    return FAILURE;
}

int MySqlDatabase::Update_dlms_on_demand_request_status(unsigned int req_id, RequestStatus status, int16_t err_code)
{
    char query[128] = {0};
    std::string download_time;
    auto now = std::time(nullptr);
    auto tm = *std::localtime(&now);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    download_time = oss.str();
    // Construct SQL UPDATE query to set the status for the given request_id
    snprintf(query, sizeof(query),
             "UPDATE dlms_on_demand_request SET status='%d',error_code = %d,download_time = '%s' WHERE request_id=%u;",
             static_cast<int>(status), err_code, download_time.c_str(), req_id);

    // Execute the update query
    bool ret = this->execute_query(query);

    // Log the execution result
    this->print_and_log("Update_dlms_on_demand_request_status Result: %s\n", (ret == SUCCESS ? "SUCCESS" : "FAILURE"));

    return ret;
}

int MySqlDatabase::Update_dlms_on_demand_Ping_request_status(unsigned int req_id, RequestStatus status)
{
    char query[128] = {0};
    std::string download_time;
    auto now = std::time(nullptr);
    auto tm = *std::localtime(&now);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    download_time = oss.str();
    // Construct SQL UPDATE query to set the status for the given request_id
    snprintf(query, sizeof(query),
             "UPDATE dlms_on_demand_ping_request SET status='%d',last_download_time = '%s' WHERE request_id=%u;",
             static_cast<int>(status), download_time.c_str(), req_id);

    // Execute the update query
    bool ret = this->execute_query(query);

    // Log the execution result
    this->print_and_log("Update_dlms_on_demand_Ping_request_status Result: %s\n", (ret == SUCCESS ? "SUCCESS" : "FAILURE"));

    return ret;
}

void MySqlDatabase::Update_fuota_status_flag(const char *gateway_id,
                                             int status)
{
    char query[256] = {0};

    snprintf(query, sizeof(query),
             "UPDATE odm_fuota_status_flag set fuota_status_flag = %d where "
             "gateway_id = '%s';",
             status, gateway_id);

    // Execute the update query
    bool ret = this->execute_query(query);

    if (ret == 0)
    { // ✅ SUCCESS
        this->print_and_log("[DB] 🗄️ INSERT SUCCESS ✅ \n");
    }
    else
    { // ✅ FAILURE
        this->print_and_log("[DB] 🗄️ INSERT FAILED ❌\n");
    }
}

int MySqlDatabase::Update_odm_fuota_status_flag(const char *gateway_id, int fuota_status_flag, int odm_status_flag)
{
    char query[256] = {0};
    std::string download_time;
    auto now = std::time(nullptr);
    auto tm = *std::localtime(&now);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    download_time = oss.str();
    // Construct SQL UPDATE query to set the status for the given request_id
    snprintf(query, sizeof(query),
             "UPDATE odm_fuota_status_flag SET fuota_status_flag = '%d' ,odm_status_flag='%d',last_update_time = '%s' WHERE gateway_id= '%s';",
             fuota_status_flag, odm_status_flag, download_time.c_str(), gateway_id);
    // Execute the update query
    bool ret = this->execute_query(query);

    // Log the execution result
    this->print_and_log("Update_odm_fuota_status_flag Result: %s\n", (ret == SUCCESS ? "SUCCESS" : "FAILURE"));

    return ret;
}

int MySqlDatabase::Update_odm_status_flag(const char *gateway_id, int odm_status_flag)
{
    char query[256] = {0};
    std::string download_time;
    auto now = std::time(nullptr);
    auto tm = *std::localtime(&now);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    download_time = oss.str();
    // Construct SQL UPDATE query to set the status for the given request_id
    snprintf(query, sizeof(query),
             "UPDATE odm_fuota_status_flag SET odm_status_flag='%d',last_update_time = '%s' WHERE gateway_id= '%s';",
             odm_status_flag, download_time.c_str(), gateway_id);
    // Execute the update query
    bool ret = this->execute_query(query);

    // Log the execution result
    this->print_and_log("Update_odm_fuota_status_flag Result: %s\n", (ret == SUCCESS ? "SUCCESS" : "FAILURE"));

    return ret;
}

/**
 * @brief Checks if NamePlate (NP) data is available for GATEWAY and queues missing meters
 *
 * Queries source_route_network → cross-checks name_plate_data → queues missing NPs to hesNPDataQueue
 * Extracts mesh path by skipping every other 8 bytes from path_data (copy 8/skip 8 pattern).
 *
 * @param gateway_id GATEWAY identifier string
 * @return 1=NP queued for pull, 0=no new data needed, FAILURE=DB error
 */

int MySqlDatabase::is_NP_data_available(char *gateway_id)
{
    this->print_and_log("%s Start\n", __FUNCTION__);

    if (!gateway_id)
    {
        this->print_and_log("%s: null gateway_id\n", __FUNCTION__);
        return FAILURE;
    }

    char query_buffer[512];
    std::queue<silenceND> temp_queue = MySqlDatabase::pathSrcRouteQueue;

    while (!temp_queue.empty())
    {
        silenceND &router_mac_add = temp_queue.front();

        std::string queued_mac_str(reinterpret_cast<const char *>(router_mac_add.meter_mac_address.data()),
                                   router_mac_add.meter_mac_address.size());

        // ── Query 1: Check name_plate_data ──────────────────────────────────
        snprintf(query_buffer, sizeof(query_buffer),
                 "SELECT CASE WHEN COUNT(*) > 0 THEN 1 ELSE 0 END AS result "
                 "FROM name_plate_data WHERE gateway_id = '%s' AND meter_mac_address = '%s';",
                 gateway_id, queued_mac_str.c_str());

        if (this->execute_query(query_buffer) == FAILURE)
        {
            this->print_and_log("Query 1 (name_plate_data) execution failed.\n");
            temp_queue.pop();
            continue;
        }

        MYSQL_RES *res = mysql_store_result(this->mysql);
        if (!res)
        {
            temp_queue.pop();
            continue;
        }

        MYSQL_ROW row = mysql_fetch_row(res);
        bool np_available = false;
        if (row && row[0])
            np_available = (std::stoi(row[0]) == 1);
        mysql_free_result(res);

        this->print_and_log("NP data available for (%s): %s\n",
                            queued_mac_str.c_str(), np_available ? "TRUE" : "FALSE");

        // ── Query 2: Check meter_details (manufacture name) ─────────────────
        bool manufacture_available = false;

        if (np_available)
        {
            snprintf(query_buffer, sizeof(query_buffer),
                     "SELECT CASE WHEN COUNT(*) > 0 THEN 1 ELSE 0 END AS result "
                     "FROM meter_details WHERE meter_mac_address = '%s' AND meter_manufacture_name IS NOT NULL;",
                     queued_mac_str.c_str());

            if (this->execute_query(query_buffer) == FAILURE)
            {
                this->print_and_log("Query 2 (meter_details) execution failed.\n");
                temp_queue.pop();
                continue;
            }

            res = mysql_store_result(this->mysql);
            if (!res)
            {
                temp_queue.pop();
                continue;
            }

            row = mysql_fetch_row(res);
            if (row && row[0])
                manufacture_available = (std::stoi(row[0]) == 1);
            mysql_free_result(res);

            this->print_and_log("Meter manufacture name available for (%s): %s\n",
                                queued_mac_str.c_str(), manufacture_available ? "TRUE" : "FALSE");
        }

        // ── Decision: queue for NP pull only if BOTH checks fail ────────────
        if (!np_available || !manufacture_available)
        {
            this->print_and_log("❌ NP data incomplete or missing for (%s)\n", queued_mac_str.c_str());

            if (this->hesNPDataQueue.size() >= 500)
            {
                this->print_and_log("HES NP data queue full, dropping oldest packet\n");
                this->hesNPDataQueue.pop();
            }

            this->hesNPDataQueue.emplace(router_mac_add.meter_mac_address.data(), 16,
                                         router_mac_add.path_record.data(),
                                         static_cast<uint8_t>(router_mac_add.path_record.size()),
                                         router_mac_add.hop_count);

            this->print_and_log("Queued [%.*s], path[%.*s] hop count[%d]\n",
                                16, (char *)router_mac_add.meter_mac_address.data(),
                                static_cast<int>(router_mac_add.path_record.size()), (char *)router_mac_add.path_record.data(),
                                router_mac_add.hop_count);
        }
        else
        {
            this->print_and_log("✅ NP data complete for (%s), skipping queue\n", queued_mac_str.c_str());
        }

        temp_queue.pop();
    }

    return SUCCESS;
}

bool MySqlDatabase::if_parameter_config(char *mac_address)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buf[512] = {0};
    snprintf(query_buf, sizeof(query_buf),
             "SELECT CASE WHEN dlms_parameter_config IS NOT NULL "
             "THEN 1 ELSE 0 END AS result "
             "FROM meter_details WHERE meter_mac_address = '%s' LIMIT 1;",
             mac_address);

    if (this->execute_query(query_buf) != 0)
    {
        this->print_and_log("%s: query failed\n", __FUNCTION__);
        return false;
    }

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row = mysql_fetch_row(res);
    bool available = false;

    if (row && row[0])
        available = (std::stoi(row[0]) == 1);

    mysql_free_result(res);

    this->print_and_log("DLMS parameter config available for (%s): %s\n",
                        mac_address, available ? "TRUE" : "FALSE");
    return available;
}

int MySqlDatabase::fetch_parameter_config_status(char *meter_address)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    if (!meter_address)
    {
        this->print_and_log("%s: null meter_address\n", __FUNCTION__);
        return FAILURE;
    }

    char query_buf[512] = {0};

    // ── Fetch dlms_parameter_config for this meter ───────────────────────
    snprintf(query_buf, sizeof(query_buf),
             "SELECT dlms_parameter_config "
             "FROM meter_details "
             "WHERE meter_mac_address = '%s' "
             "LIMIT 1;",
             meter_address);

    if (this->execute_query(query_buf) != 0)
    {
        this->print_and_log("%s: query failed for (%s)\n",
                            __FUNCTION__, meter_address);
        return FAILURE;
    }

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
    {
        this->print_and_log("%s: mysql_store_result failed\n", __FUNCTION__);
        return FAILURE;
    }

    MYSQL_ROW row = mysql_fetch_row(res);

    // ── No row found for this meter ──────────────────────────────────────
    if (!row)
    {
        this->print_and_log("%s: no record found for (%s)\n",
                            __FUNCTION__, meter_address);
        mysql_free_result(res);
        return FAILURE;
    }

    // ── Row found but dlms_parameter_config column is NULL ───────────────
    if (!row[0])
    {
        this->print_and_log("%s: dlms_parameter_config is NULL for (%s)\n",
                            __FUNCTION__, meter_address);
        mysql_free_result(res);
        return FAILURE;
    }

    // ── Row found and value present — parse the config byte ─────────────
    int config_byte = atoi(row[0]);

    mysql_free_result(res);

    this->print_and_log("%s: dlms_parameter_config = %d (0x%02X) for (%s)\n",
                        __FUNCTION__, config_byte, config_byte, meter_address);

    return config_byte;
}

int MySqlDatabase::get_meter_details_from_db(const std::string &manufacturer, const std::string &meter_firmware_version, char *gateway_id)
{
    this->print_and_log("%s Start\n", __FUNCTION__); // Function entry log

    char query_buffer[512] = {0}; // Query buffer

    // Query meter_details for given MAC + GATEWAY
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT meter_address FROM meter_details WHERE meter_manufacture_name = '%s' AND meter_firmware_version = '%s' and gateway_id ='%s';",
             manufacturer.c_str(),
             meter_firmware_version.c_str(), gateway_id);

    if (this->execute_query(query_buffer) == FAILURE) // Execute query (non-zero = FAILURE)
    {
        return FAILURE;
    }

    MYSQL_ROW row;     // Row iterator
    MYSQL_RES *result; // Query result set

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        result = mysql_store_result(this->mysql);
    }

    if (result != nullptr)
    {
        if (mysql_num_rows(result) > 0)
        {
            Client *caller = dynamic_cast<Client *>(this);
            while ((row = mysql_fetch_row(result)) != nullptr) // Fetch rows
            {
                this->print_and_log("meter_serial_number [%s],manufacturer [%s], firmware_version [%s]\n", row[0], manufacturer.c_str(), meter_firmware_version.c_str());
                if (caller)
                {
                    caller->addMeter(row[0], manufacturer.c_str(), meter_firmware_version.c_str());
                }
                else
                {
                    this->print_and_log("get_meter_details_from_db: not called on a Client instance, skipping addMeter\n");
                }
            }

            {
                std::lock_guard<std::mutex> lock(this->mysql_mutex);
                mysql_free_result(result); // Cleanup result set
            }
            return SUCCESS; // Meter details found
        }
        {
            std::lock_guard<std::mutex> lock(this->mysql_mutex);
            mysql_free_result(result); // Cleanup result set
        }
    }

    return FAILURE; // Meter details not found
}

int MySqlDatabase::get_alternate_source_route_network_from_db(uint8_t *router_mac_address, char *gateway_id)
{
    router_mac_address[16] = '\0'; // Ensure input MAC is null-terminated
    this->print_and_log("Get Alternate Path for (%s)\n", router_mac_address);

    int num_row = 0;   // Number of alternate route records found
    MYSQL_ROW row;     // Row iterator
    MYSQL_RES *result; // Query result set

    int return_value = FAILURE;    // Default: no alternate path available
    char query_buffer[4096] = {0}; // Large buffer for path-containing query

    // check if already there in queue
    std::queue<path_data_record> temp_queue = MySqlDatabase::hesATPathQueue; // Copy queue

    bool already_queued = false;

    while (!temp_queue.empty())
    {
        auto &queued_record = temp_queue.front();

        // Find actual string lengths first
        size_t md_len = strnlen((char *)router_mac_address, 64);
        // size_t queued_len = queued_record.meter_manufacture_name.size();

        if (memcmp(queued_record.router_mac_address.data(), router_mac_address, md_len) == 0)
        {
            this->print_and_log("alter path for '%s' already queued - SKIPPING\n", router_mac_address);
            already_queued = true;
            break;
        }
        temp_queue.pop();
    }

    if (already_queued)
    {
        return SUCCESS; // Skip to next meter
    }

    // Query alternate routes matching router MAC + GATEWAY
    sprintf(query_buffer, "select gateway_id, target_mac_address, hop_count, path from alternate_source_route_network where target_mac_address='%s' and gateway_id = '%s' LIMIT 2;", router_mac_address, gateway_id);

    if (this->execute_query(query_buffer)) // Execute query (non-zero = FAILURE)
    {
        return FAILURE;
    }

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        result = mysql_store_result(this->mysql);
    }

    if (result != nullptr)
    {
        num_row = mysql_num_rows(result); // Count matching alternate routes

        if (num_row > 0)
        {
            while ((row = mysql_fetch_row(result)) != nullptr)
            {
                uint8_t gateway_id[17] = {0};         // GATEWAY ID from alternate route record
                uint8_t target_mac_address[17] = {0}; // Target MAC from record
                uint8_t hop_count = 0;                // Hop count from record
                uint8_t path_data[512] = {0};         // Raw path data from record

                if (!(row[0]) || !(row[1])) // Skip incomplete records
                {
                    continue;
                }
                hop_count = static_cast<uint8_t>(atoi(row[2])); // Parse hop count (col 2)
                memcpy(&gateway_id[0], (uint8_t *)row[0], 16);  // Copy GATEWAY ID (col 0)
                gateway_id[16] = '\0';

                memcpy(&target_mac_address[0], (uint8_t *)row[1], 16); // Copy target MAC (col 1)
                target_mac_address[16] = '\0';

                memcpy(&path_data[0], (uint8_t *)row[3], hop_count * 16); // Copy path data (col 3)
                path_data[hop_count * 16] = '\0';

                unsigned long *lengths = mysql_fetch_lengths(result);
                size_t path_bytes = (lengths && lengths[3]) ? static_cast<size_t>(lengths[3]) : 0;

                dest_address.clear(); // Clear destination path buffer

                size_t total_length = hop_count * 16; // Total raw path length

                size_t copy_start = 8; // Skip first 8 bytes

                // Path extraction: copy 8 bytes, skip 8 bytes pattern
                while (copy_start + 8 <= total_length)
                {
                    // Copy next 8 bytes after skipping previous 8
                    for (size_t i = 0; i < 8; i++)
                    {
                        dest_address.push_back(path_data[copy_start + i]);
                    }
                    copy_start += 16; // Advance by 16 (8 copy + 8 skip)
                }

                dest_address.push_back(0); // Null terminate extracted path

                if (path_bytes > 16) // Valid path length detected
                {
                    auto qsize = this->hesATPathQueue.size(); // Check alternate path queue

                    if (qsize >= 500) // Queue full → drop oldest
                    {
                        this->print_and_log("HES data queue full, dropping oldest packet\n");
                        this->hesATPathQueue.pop();
                    }

                    // Queue alternate path: MAC(16), path(16B/hop), hops
                    this->hesATPathQueue.emplace(target_mac_address, 16, (uint8_t *)dest_address.data(), hop_count * 16, hop_count);

                    this->print_and_log("Queued alternate path for target_mac_address: %s, path: %s, hop count: %d\n", target_mac_address, (uint8_t *)dest_address.data(), hop_count);
                    return_value = 1; // Success: alternate path queued
                }
            }
        }
        else
        {
            this->print_and_log("No Alternate Path Found For (%s)\n", router_mac_address);
            return FAILURE;
        }

        {
            std::lock_guard<std::mutex> lock(this->mysql_mutex);
            mysql_free_result(result); // Cleanup result set
        }
    }

    return return_value;
}
int MySqlDatabase::insert_update_dlms_parameter_config(const char *meter_mac_address, int dlms_parameter_config, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    if (!meter_mac_address || !gateway_id)
    {
        this->print_and_log("%s: null input\n", __FUNCTION__);
        return FAILURE;
    }

    size_t mac_len = strnlen(meter_mac_address, 17);
    if (mac_len != 16)
    {
        this->print_and_log("%s: invalid meter_mac_address length=%zu for (%s)\n",
                            __FUNCTION__, mac_len,
                            meter_mac_address);
        return FAILURE;
    }

    char query_buf[512] = {0};
    char meter_address_suffix[9] = {0}; // last 8 chars from full MAC
    memcpy(meter_address_suffix, meter_mac_address + 8, 8);
    meter_address_suffix[8] = '\0';

    // ── Step 1: Check if row exists in meter_details for this gateway and meter
    snprintf(query_buf, sizeof(query_buf),
             "SELECT CASE WHEN COUNT(*) > 0 THEN 1 ELSE 0 END AS result "
             "FROM meter_details WHERE meter_mac_address = '%s' "
             "AND meter_address = '%s' AND gateway_id = '%s';",
             meter_mac_address, meter_address_suffix, gateway_id);

    if (this->execute_query(query_buf) != 0)
    {
        this->print_and_log("%s: existence check query failed for (%s)\n", __FUNCTION__, meter_mac_address);
        return FAILURE;
    }

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
    {
        this->print_and_log("%s: mysql_store_result failed for (%s)\n", __FUNCTION__, meter_mac_address);
        return FAILURE;
    }

    MYSQL_ROW row = mysql_fetch_row(res);
    bool row_exists = false;
    if (row && row[0])
        row_exists = (std::stoi(row[0]) == 1);
    mysql_free_result(res);

    this->print_and_log("%s: row exists for (%s): %s\n",
                        __FUNCTION__, meter_mac_address,
                        row_exists ? "TRUE" : "FALSE");

    if (row_exists)
    {
        snprintf(query_buf, sizeof(query_buf),
                 "UPDATE meter_details SET dlms_parameter_config = '%d', last_download_time = '%s' "
                 "WHERE meter_mac_address = '%s' AND meter_address = '%s' AND gateway_id = '%s';",
                 dlms_parameter_config,
                 this->now().c_str(),
                 meter_mac_address, meter_address_suffix, gateway_id);

        if (this->execute_query(query_buf) != 0)
        {
            this->print_and_log("%s: UPDATE failed for (%s)\n",
                                __FUNCTION__, meter_mac_address);
            return FAILURE;
        }

        this->print_and_log("%s: UPDATE success for (%s)\n",
                            __FUNCTION__, meter_mac_address);
    }
    else
    {
        snprintf(query_buf, sizeof(query_buf),
                 "INSERT INTO meter_details "
                 "(meter_mac_address, dlms_parameter_config, last_download_time, meter_address, gateway_id) "
                 "VALUES ('%s', '%d', '%s', '%s','%s');",
                 meter_mac_address,
                 dlms_parameter_config,
                 this->now().c_str(), meter_address_suffix, gateway_id);

        if (this->execute_query(query_buf) != 0)
        {
            this->print_and_log("%s: INSERT failed for (%s)\n",
                                __FUNCTION__, meter_mac_address);
            return FAILURE;
        }

        this->print_and_log("%s: INSERT success for (%s)\n",
                            __FUNCTION__, meter_mac_address);
    }

    return SUCCESS;
}

int MySqlDatabase::insert_name_plate_db(const char *target_mac_address, const char *gateway_id, const ODM_NamePlateProfile name_plate, std::string &time_str)
{
    char query_buffer[2048] = {0}; // Larger buffer for safety

    if (this->dlms_parameter_config_data_available != 7)
    {
        // PHASE 1: Insert/Update name_plate_data (ALWAYS insert)
        snprintf(query_buffer, sizeof(query_buffer),
                 "INSERT INTO name_plate_data "
                 "(meter_mac_address, gateway_id, meter_serial_number, device_id, "
                 "manufacturer_name, firmware_version_for_meter, meter_type, "
                 "category, current_rating, meter_manufacture_year, "
                 "last_download_time, push_alaram) "
                 "VALUES ('%s','%s','%s','%s','%s','%s','%d','%s','%s','%s','%s','%d')",
                 target_mac_address, gateway_id,
                 std::string((char *)name_plate.data.at(NP_METER_SERIALNUMBER)[0].getOctetString().data(), name_plate.data.at(NP_METER_SERIALNUMBER)[0].getOctetString().size()).c_str(),
                 std::string((char *)name_plate.data.at(NP_DEVICE_ID)[0].getOctetString().data(), name_plate.data.at(NP_DEVICE_ID)[0].getOctetString().size()).c_str(),
                 std::string((char *)name_plate.data.at(NP_MANUFACTURE_NAME)[0].getOctetString().data(), name_plate.data.at(NP_MANUFACTURE_NAME)[0].getOctetString().size()).c_str(),
                 std::string((char *)name_plate.data.at(NP_METER_FIRMWARE)[0].getOctetString().data(), name_plate.data.at(NP_METER_FIRMWARE)[0].getOctetString().size()).c_str(),
                 static_cast<int>(name_plate.data.at(NP_METER_PHASE)[0].getAsFloat(1.0)) / 6,
                 std::string((char *)name_plate.data.at(NP_CATEGORY)[0].getOctetString().data(), name_plate.data.at(NP_CATEGORY)[0].getOctetString().size()).c_str(),
                 std::string((char *)name_plate.data.at(NP_CURRENT_RATING)[0].getOctetString().data(), name_plate.data.at(NP_CURRENT_RATING)[0].getOctetString().size()).c_str(),
                 name_plate.data.at(NP_MANUFACTURE_YEAR)[0].to_string().c_str(),
                 time_str.c_str(), 0);
    }
    else
    {
        snprintf(query_buffer, sizeof(query_buffer),
                 "INSERT INTO name_plate_data "
                 "(meter_mac_address, gateway_id, meter_serial_number, device_id, "
                 "manufacturer_name, firmware_version_for_meter, meter_type, "
                 "category, current_rating, meter_manufacture_year, "
                 "last_download_time, push_alaram) "
                 "VALUES ('%s','%s','%s','%s','%s','%s','%d','%s','%s','%s','%s','%d')",
                 target_mac_address, gateway_id,
                 std::string((char *)name_plate.data.at(HPL_HDLC_NP_METER_SERIALNUMBER)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_METER_SERIALNUMBER)[0].getOctetString().size()).c_str(),
                 std::string((char *)name_plate.data.at(HPL_HDLC_NP_DEVICE_ID)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_DEVICE_ID)[0].getOctetString().size()).c_str(),
                 std::string((char *)name_plate.data.at(HPL_HDLC_NP_MANUFACTURE_NAME)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_MANUFACTURE_NAME)[0].getOctetString().size()).c_str(),
                 std::string((char *)name_plate.data.at(HPL_HDLC_NP_METER_FIRMWARE)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_METER_FIRMWARE)[0].getOctetString().size()).c_str(),
                 static_cast<int>(name_plate.data.at(HPL_HDLC_NP_METER_PHASE)[0].getAsFloat(1.0)) / 6,
                 std::string((char *)name_plate.data.at(HPL_HDLC_NP_CATEGORY)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_CATEGORY)[0].getOctetString().size()).c_str(),
                 std::string((char *)name_plate.data.at(HPL_HDLC_NP_CURRENT_RATING)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_CURRENT_RATING)[0].getOctetString().size()).c_str(),
                 name_plate.data.at(HPL_HDLC_NP_MANUFACTURE_YEAR)[0].to_string().c_str(),
                 time_str.c_str(), 0);
    }

    if (execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("❌ Failed to execute INSERT INTO name_plate_data\n");
        return FAILURE;
    }
    memset(query_buffer, 0, sizeof(query_buffer));

    // PHASE 2: Check meter_details existence
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT COUNT(*) FROM meter_details WHERE gateway_id='%s' AND meter_mac_address='%s';", gateway_id, target_mac_address);

    if (execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("❌ Failed to execute meter_details COUNT query\n");
        return FAILURE;
    }
    memset(query_buffer, 0, sizeof(query_buffer));
    MYSQL_RES *result = mysql_store_result(this->mysql);
    if (result != nullptr)
    {
        MYSQL_ROW row = mysql_fetch_row(result);
        if (row == nullptr || row[0] == nullptr)
        {
            this->print_and_log(
                "❌ mysql_fetch_row failed or row[0] is NULL\n");

            mysql_free_result(result);
            return FAILURE;
        }

        int row_count = atoi(row[0]);
        mysql_free_result(result);
        if (this->dlms_parameter_config_data_available != 7)
        {
            if (row_count > 0)
            {

                // UPDATE existing meter_details
                this->print_and_log("🔄 Updating meter_details for MAC: %s\n", target_mac_address);
                snprintf(query_buffer, sizeof(query_buffer),
                         "UPDATE meter_details SET "
                         "gateway_id='%s', meter_mac_address='%s', device_id='%s', "
                         "meter_manufacture_name='%s', meter_firmware_version='%s', "
                         "meter_phase='%d', category='%s', current_rating='%s', "
                         "manufacture_year='%s', last_download_time='%s' "
                         "WHERE gateway_id='%s' AND meter_mac_address='%s';",
                         gateway_id, target_mac_address,
                         std::string((char *)name_plate.data.at(NP_DEVICE_ID)[0].getOctetString().data(), name_plate.data.at(NP_DEVICE_ID)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(NP_MANUFACTURE_NAME)[0].getOctetString().data(), name_plate.data.at(NP_MANUFACTURE_NAME)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(NP_METER_FIRMWARE)[0].getOctetString().data(), name_plate.data.at(NP_METER_FIRMWARE)[0].getOctetString().size()).c_str(),
                         static_cast<int>(name_plate.data.at(NP_METER_PHASE)[0].getAsFloat(1.0)) / 6,
                         std::string((char *)name_plate.data.at(NP_CATEGORY)[0].getOctetString().data(), name_plate.data.at(NP_CATEGORY)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(NP_CURRENT_RATING)[0].getOctetString().data(), name_plate.data.at(NP_CURRENT_RATING)[0].getOctetString().size()).c_str(),
                         name_plate.data.at(NP_MANUFACTURE_YEAR)[0].to_string().c_str(),
                         time_str.c_str(),
                         gateway_id, target_mac_address);

                if (execute_query(query_buffer) == FAILURE)
                {
                    this->print_and_log("❌ Failed to UPDATE meter_details\n");
                    return FAILURE;
                }
            }
            else
            {
                // INSERT new meter_details
                this->print_and_log("➕ Inserting new meter_details for MAC: %s\n", target_mac_address);
                snprintf(query_buffer, sizeof(query_buffer),
                         "INSERT INTO meter_details "
                         "(gateway_id, meter_mac_address, meter_address, device_id, "
                         "meter_manufacture_name, meter_firmware_version, meter_phase, "
                         "category, current_rating, manufacture_year, last_download_time) "
                         "VALUES ('%s','%s','%s','%s','%s','%s','%d','%s','%s','%s','%s')",
                         gateway_id, target_mac_address,
                         std::string((char *)name_plate.data.at(NP_METER_SERIALNUMBER)[0].getOctetString().data(), name_plate.data.at(NP_METER_SERIALNUMBER)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(NP_DEVICE_ID)[0].getOctetString().data(), name_plate.data.at(NP_DEVICE_ID)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(NP_MANUFACTURE_NAME)[0].getOctetString().data(), name_plate.data.at(NP_MANUFACTURE_NAME)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(NP_METER_FIRMWARE)[0].getOctetString().data(), name_plate.data.at(NP_METER_FIRMWARE)[0].getOctetString().size()).c_str(),
                         static_cast<int>(name_plate.data.at(NP_METER_PHASE)[0].getAsFloat(1.0)) / 6,
                         std::string((char *)name_plate.data.at(NP_CATEGORY)[0].getOctetString().data(), name_plate.data.at(NP_CATEGORY)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(NP_CURRENT_RATING)[0].getOctetString().data(), name_plate.data.at(NP_CURRENT_RATING)[0].getOctetString().size()).c_str(),
                         name_plate.data.at(NP_MANUFACTURE_YEAR)[0].to_string().c_str(),
                         time_str.c_str());

                if (execute_query(query_buffer) == FAILURE)
                {
                    this->print_and_log("❌ Failed to INSERT meter_details\n");
                    return FAILURE;
                }
            }
        }
        else
        {
            if (row_count > 0)
            {

                // UPDATE existing meter_details
                this->print_and_log("🔄 Updating meter_details for MAC: %s\n", target_mac_address);
                snprintf(query_buffer, sizeof(query_buffer),
                         "UPDATE meter_details SET "
                         "gateway_id='%s', meter_mac_address='%s', device_id='%s', "
                         "meter_manufacture_name='%s', meter_firmware_version='%s', "
                         "meter_phase='%d', category='%s', current_rating='%s', "
                         "manufacture_year='%s', last_download_time='%s' "
                         "WHERE gateway_id='%s' AND meter_mac_address='%s';",
                         gateway_id, target_mac_address,
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_DEVICE_ID)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_DEVICE_ID)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_MANUFACTURE_NAME)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_MANUFACTURE_NAME)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_METER_FIRMWARE)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_METER_FIRMWARE)[0].getOctetString().size()).c_str(),
                         static_cast<int>(name_plate.data.at(HPL_HDLC_NP_METER_PHASE)[0].getAsFloat(1.0)) / 6,
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_CATEGORY)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_CATEGORY)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_CURRENT_RATING)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_CURRENT_RATING)[0].getOctetString().size()).c_str(),
                         name_plate.data.at(HPL_HDLC_NP_MANUFACTURE_YEAR)[0].to_string().c_str(),
                         time_str.c_str(),
                         gateway_id, target_mac_address);

                if (execute_query(query_buffer) == FAILURE)
                {
                    this->print_and_log("❌ Failed to UPDATE meter_details\n");
                    return FAILURE;
                }
            }
            else
            {
                // INSERT new meter_details
                this->print_and_log("➕ Inserting new meter_details for MAC: %s\n", target_mac_address);
                snprintf(query_buffer, sizeof(query_buffer),
                         "INSERT INTO meter_details "
                         "(gateway_id, meter_mac_address, meter_address, device_id, "
                         "meter_manufacture_name, meter_firmware_version, meter_phase, "
                         "category, current_rating, manufacture_year, last_download_time) "
                         "VALUES ('%s','%s','%s','%s','%s','%s','%d','%s','%s','%s','%s')",
                         gateway_id, target_mac_address,
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_METER_SERIALNUMBER)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_METER_SERIALNUMBER)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_DEVICE_ID)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_DEVICE_ID)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_MANUFACTURE_NAME)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_MANUFACTURE_NAME)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_METER_FIRMWARE)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_METER_FIRMWARE)[0].getOctetString().size()).c_str(),
                         static_cast<int>(name_plate.data.at(HPL_HDLC_NP_METER_PHASE)[0].getAsFloat(1.0)) / 6,
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_CATEGORY)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_CATEGORY)[0].getOctetString().size()).c_str(),
                         std::string((char *)name_plate.data.at(HPL_HDLC_NP_CURRENT_RATING)[0].getOctetString().data(), name_plate.data.at(HPL_HDLC_NP_CURRENT_RATING)[0].getOctetString().size()).c_str(),
                         name_plate.data.at(HPL_HDLC_NP_MANUFACTURE_YEAR)[0].to_string().c_str(),
                         time_str.c_str());

                if (execute_query(query_buffer) == FAILURE)
                {
                    this->print_and_log("❌ Failed to INSERT meter_details\n");
                    return FAILURE;
                }
            }
        }
    }
    else
    {
        this->print_and_log("❌ No result from meter_details query\n");
        return FAILURE;
    }

    this->print_and_log("✅ Name plate data saved successfully for %s\n", target_mac_address);
    return SUCCESS;
}

int MySqlDatabase::check_for_scalar_profile(char *gateway_id)
{
    this->print_and_log("%s Start\n", __FUNCTION__);

    char query_buffer[512];
    MYSQL_RES *result = nullptr;
    MYSQL_RES *result2 = nullptr;
    int return_value = 0; // 1=missing profile queued

    //  Query 1: Get ALL meter details for this GATEWAY
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT meter_manufacture_name,meter_mac_address,meter_phase,meter_firmware_version FROM meter_details WHERE gateway_id = '%s' AND meter_manufacture_name IS NOT NULL AND meter_manufacture_name<> '' AND meter_firmware_version IS NOT NULL AND meter_firmware_version<> '';", gateway_id);

    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("Query 1 failed\n");
        return FAILURE;
    }

    result = mysql_store_result(this->mysql);
    if (!result)
    {
        this->print_and_log("mysql_store_result failed for Query 1\n");
        return FAILURE;
    }

    //  Process each meter
    MYSQL_ROW row;

    while ((row = mysql_fetch_row(result)) != nullptr)
    {
        if (!row[0] || !row[1] || !row[2] || !row[3])
        {
            continue; // Skip incomplete records
        }

        uint8_t meter_manufacture_name_md[65] = {0};
        uint8_t meter_mac_address[17] = {0};
        uint8_t meter_fw_version[65] = {0};
        uint8_t meter_phase = atoi(row[2]);

        memcpy(meter_manufacture_name_md, row[0], strnlen(row[0], 64));
        meter_manufacture_name_md[64] = '\0';

        memcpy(meter_fw_version, row[3], strnlen(row[3], 64));
        meter_fw_version[64] = '\0';

        memcpy(meter_mac_address, row[1], strnlen(row[1], 16));
        meter_mac_address[16] = '\0';

        this->print_and_log("Processing: %s | %s | Phase=%d\n",
                            meter_manufacture_name_md, meter_mac_address,
                            meter_phase);

        //  Check queue (avoid duplicates)
        bool already_queued = false;

        std::queue<meter_details> temp_queue = MySqlDatabase::meterDetailsQueue;
        while (!temp_queue.empty())
        {
            meter_details &q = temp_queue.front();

            // Compare using exact lengths (avoid comparing vector bytes past its
            // size)
            size_t q_man_len = q.meter_manufacture_name.size();
            size_t q_fw_len = q.meter_fw_version.size();
            size_t row_man_len =
                strnlen(reinterpret_cast<char *>(meter_manufacture_name_md), 64);
            size_t row_fw_len =
                strnlen(reinterpret_cast<char *>(meter_fw_version), 64);

            // this->print_and_log("Comparing with queued: %.*s [%.*s]  vs| %.*s
            // [%.*s]\n",
            //     static_cast<int>(q_man_len),
            //     reinterpret_cast<char*>(q.meter_manufacture_name.data()),
            //     static_cast<int>(q_fw_len),
            //     reinterpret_cast<char*>(q.meter_fw_version.data()),
            //     static_cast<int>(row_man_len),
            //     reinterpret_cast<char*>(meter_manufacture_name_md),
            //     static_cast<int>(row_fw_len),
            //     reinterpret_cast<char*>(meter_fw_version));

            if (q_man_len == row_man_len && q_fw_len == row_fw_len &&
                memcmp(q.meter_manufacture_name.data(), meter_manufacture_name_md,
                       row_man_len) == 0 &&
                memcmp(q.meter_fw_version.data(), meter_fw_version, row_fw_len) ==
                    0)
            {
                already_queued = true;
                break;
            }
            temp_queue.pop();
        }

        if (already_queued)
        {
            this->print_and_log("Manufacturer '%s' already queued - SKIP\n",
                                meter_manufacture_name_md);
            continue;
        }

        //  Query 2: Check scalar attributes
        snprintf(query_buffer, sizeof(query_buffer),
                 "SELECT attribute_id FROM meter_supported_attributes "
                 "WHERE manufacturer_name='%s' AND firmware_version='%s'",
                 meter_manufacture_name_md, meter_fw_version);

        if (this->execute_query(query_buffer) == FAILURE)
        {
            this->print_and_log("Attribute query failed\n");
            continue;
        }

        result2 = mysql_store_result(this->mysql);
        if (!result2)
            continue;

        // Parse attributes
        bool has_ip = false, has_bh = false, has_dlp = false, has_blp = false;
        MYSQL_ROW row2;
        while ((row2 = mysql_fetch_row(result2)) != nullptr)
        {
            if (!row2[0])
                continue;

            unsigned int attr_id = 0;
            sscanf(row2[0], "%x", &attr_id);

            switch (attr_id)
            {
                case attribute_id_ip:
                    has_ip = true;
                    break;
                case attribute_id_bh:
                    has_bh = true;
                    break;
                case attribute_id_dlp:
                    has_dlp = true;
                    break;
                case attribute_id_blp:
                    has_blp = true;
                    break;
            }
        }

        mysql_free_result(result2); // ✅ Cleanup

        //  Queue missing profiles
        if (!has_ip)
        {
            this->enqueue_info(meter_manufacture_name_md, 1, meter_mac_address,
                               meter_phase, gateway_id, meter_fw_version);
            return_value = 1;
        }
        if (!has_bh)
        {
            this->enqueue_info(meter_manufacture_name_md, 2, meter_mac_address,
                               meter_phase, gateway_id, meter_fw_version);
            return_value = 1;
        }
        if (!has_dlp)
        {
            this->enqueue_info(meter_manufacture_name_md, 3, meter_mac_address,
                               meter_phase, gateway_id, meter_fw_version);
            return_value = 1;
        }
        if (!has_blp)
        {
            this->enqueue_info(meter_manufacture_name_md, 4, meter_mac_address,
                               meter_phase, gateway_id, meter_fw_version);
            return_value = 1;
        }
    }

    //  FINAL CLEANUP
    if (result)
        mysql_free_result(result);

    this->print_and_log("%s End → return %d\n", __FUNCTION__, return_value);
    return return_value;
}

bool MySqlDatabase::enqueue_info(uint8_t *meter_manufacture_name, uint16_t attribute_id, uint8_t *meter_mac_address, uint8_t meter_phase, char *gateway_id, uint8_t *meter_fw_version)
{
    this->print_and_log("%s: MAC=%.*s attr=%04X\n", __FUNCTION__, 16, meter_mac_address, attribute_id);

    // ✅ ENFORCE queue limit
    if (this->meterDetailsQueue.size() >= 500)
    {
        this->print_and_log("Queue FULL (50/50) → drop oldest\n");
        this->meterDetailsQueue.pop();
    }

    std::vector<uint8_t> dest_address; // Extracted path
    uint8_t cached_hop_count = 0;
    bool use_cache = false;
    uint8_t path_record[65] = {0};

    // ✅ STEP 1: FAST QUEUE SCAN (microseconds)
    std::queue<meter_details> temp_queue = this->meterDetailsQueue;
    while (!temp_queue.empty())
    {
        const meter_details &entry = temp_queue.front();

        // Compare MAC (first 16 bytes)
        if (memcmp(entry.meter_mac_address.data(), meter_mac_address, 16) == 0)
        {
            // Copy cached path + hops
            dest_address.assign(entry.path_record.begin(), entry.path_record.end());
            cached_hop_count = entry.hop_count;
            use_cache = true;
            break;
        }
        temp_queue.pop();
    }

    if (!use_cache)
    {
        bool path_found = false;
        size_t path_len = 0;

        std::queue<silenceND> temp_queue2 = MySqlDatabase::pathSrcRouteQueue; // Copy queue again (original unchanged)

        while (!temp_queue2.empty())
        {
            silenceND &router_mac_add = temp_queue2.front(); // Get front queue element (meter record)

            if (memcmp((uint8_t *)router_mac_add.meter_mac_address.data(), meter_mac_address, 16) == 0)
            {
                path_len = router_mac_add.path_record.size();
                memcpy(path_record, router_mac_add.path_record.data(), path_len);
                path_record[path_len] = '\0';
                cached_hop_count = router_mac_add.hop_count;
                path_found = true;
                break;
            }
            temp_queue2.pop(); // Remove processed queue element
        }

        if (!path_found)
        {
            // ✅ Gateway fallback
            this->print_and_log("path not found for MAC=%s [%s]\n", meter_mac_address, gateway_id);
            return false;
        }
        // Determine actual lengths (manufacturer/fw strings are fixed max 64 bytes)
        size_t man_len = strnlen(reinterpret_cast<const char *>(meter_manufacture_name), 64);
        uint8_t fw_len = static_cast<uint8_t>(strnlen(reinterpret_cast<const char *>(meter_fw_version), 64));

        this->meterDetailsQueue.emplace(meter_manufacture_name, man_len, // Manufacturer
                                        meter_fw_version, fw_len,
                                        meter_mac_address, 16,                        // Meter MAC (16B)
                                        path_record, static_cast<uint8_t>(path_len),  // Extracted path
                                        attribute_id, cached_hop_count, meter_phase); // Profile ID, hops, phase
    }
    else
    {

        size_t man_len = strnlen(reinterpret_cast<const char *>(meter_manufacture_name), 64);
        uint8_t fw_len = static_cast<uint8_t>(strnlen(reinterpret_cast<const char *>(meter_fw_version), 64));
        uint8_t path_size = static_cast<uint8_t>(dest_address.size());

        this->meterDetailsQueue.emplace(meter_manufacture_name, man_len, // Manufacturer
                                        meter_fw_version, fw_len,
                                        meter_mac_address, 16,                        // Meter MAC (16B)
                                        dest_address.data(), path_size,               // Extracted path
                                        attribute_id, cached_hop_count, meter_phase); // Profile ID, hops, phase
    }
    return true;
}

int MySqlDatabase::fetch_path_record_from_src_route_network_db(char *gateway_id)
{
    this->print_and_log("%s Start\n", __FUNCTION__);

    MYSQL_ROW row;
    MYSQL_RES *result;
    char query_buffer[256] = {0};
    std::vector<uint8_t> dest_address;

    // Fetch last 8 bytes of gateway and enqueue
    dest_address.clear(); // Clear global destination address buffer

    size_t total_length = 16; // Total raw path length in bytes

    size_t copy_start = 8; // Skip initial 8 bytes (likely source MAC/header)

    while (copy_start + 8 <= total_length)
    {
        // Copy next 8 bytes after skipping previous 8
        for (size_t i = 0; i < 8; i++)
        {
            dest_address.push_back(gateway_id[copy_start + i]);
        }
        copy_start += 16; // Skip next 8 bytes after copying 8 bytes
    }
    dest_address.push_back(0); // Null terminate extracted path

    // Enqueue Gateway details to pull
    auto qsize = this->pathSrcRouteQueue.size(); // Check NamePlate queue size

    if (qsize >= 500) // Queue full (max 10) → drop oldest entry
    {
        this->print_and_log("HES data queue full, dropping oldest packet\n");
        this->pathSrcRouteQueue.pop();
    }

    // Queue for NamePlate pull: MAC(16), path_len, path, hop_count
    this->pathSrcRouteQueue.emplace((uint8_t *)gateway_id, 16, (uint8_t *)dest_address.data(), 8, 0);

    // Query source_route_network
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT path, hop_count, target_mac_address FROM source_route_network "
             "WHERE gateway_id='%s' AND disconnected_from_gateway='0'",
             gateway_id);

    if (this->execute_query(query_buffer) != SUCCESS)
    {
        return FAILURE;
    }

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        result = mysql_store_result(this->mysql);
    }
    if (!result)
    {
        return FAILURE;
    }

    if (mysql_num_rows(result) > 0)
    {
        while ((row = mysql_fetch_row(result)) != nullptr)
        {
            if (!row[0] || !row[1] || !row[2])
                continue; // Fixed: row[2]

            // ✅ DYNAMIC: Copy full path to vector (no fixed 64B!)
            std::vector<uint8_t> raw_path;
            unsigned long path_len = strlen(row[0]); // Actual MySQL string length

            if (path_len > 0)
            {
                raw_path.assign((uint8_t *)row[0], (uint8_t *)row[0] + path_len);
            }

            uint8_t hop_count = static_cast<uint8_t>(atoi(row[1]));
            uint8_t meter_mac[17] = {0};
            memcpy(meter_mac, (uint8_t *)row[2], 16);
            meter_mac[16] = '\0';

            this->print_and_log("Raw path len=%lu hops=%d MAC=%s\n",
                                path_len, hop_count, meter_mac);

            // ✅ DYNAMIC PATH EXTRACTION
            dest_address.clear(); // Clear global destination address buffer
            size_t total_length = hop_count * 16;
            size_t copy_start = 8;

            while (copy_start + 8 <= total_length && copy_start < raw_path.size())
            {
                for (size_t i = 0; i < 8; i++)
                {
                    if (copy_start + i < raw_path.size())
                    {
                        dest_address.push_back(raw_path[copy_start + i]);
                    }
                }
                copy_start += 16;
            }
            dest_address.push_back(0); // Null terminate

            // ✅ ENFORCE 64B MAX
            if (dest_address.size() > 65)
            {
                dest_address.resize(65); // Truncate + null
                dest_address[64] = 0;
            }

            // Queue size check
            if (this->pathSrcRouteQueue.size() >= 500)
            {
                this->print_and_log("Queue full → drop oldest\n");
                this->pathSrcRouteQueue.pop();
            }

            // ✅ QUEUE with ACTUAL sizes (DEEP COPY)
            this->pathSrcRouteQueue.emplace(
                meter_mac, 16,       // MAC + len
                dest_address.data(), // Dynamic path
                (hop_count * 8),     // path_len (excl null)
                hop_count);

            this->print_and_log("✅ Queued: MAC=%s path=%s hops=%d\n",
                                meter_mac, dest_address.data(), hop_count);

            get_alternate_source_route_network_from_db(meter_mac, gateway_id);
        }
    }

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        mysql_free_result(result);
    }
    return SUCCESS;
}

int MySqlDatabase::check_for_unsilenced_nodes(char *gateway_id)
{
    char query_buffer[256];      // Query 1: unsilenced FUOTA nodes
    MYSQL_RES *result = nullptr; // Result set 1: unsilenced nodes
    MYSQL_ROW row;               // Unsilenced node row

    // Query 1: Get ALL unsilenced nodes eligible for FUOTA
    snprintf(query_buffer, sizeof(query_buffer), "select distinct meter_mac_address, Fuota_status from unsilenced_nodes_for_fuota where gateway_id = '%s';", gateway_id);
    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("Query executed Failed.\n");
        return FAILURE;
    }

    result = mysql_store_result(this->mysql);

    if (result != nullptr)
    {
        uint8_t target_mac_address[17] = {0}; // Target meter MAC
        uint8_t fuota_status;                 // FUOTA status flag
        // uint8_t hop_count;                     // hop_count

        while ((row = mysql_fetch_row(result)) != nullptr)
        {
            if (!(row[0]) || !(row[1])) // Skip incomplete rows
            {
                continue;
            }

            fuota_status = static_cast<uint8_t>(atoi(row[1])); // Parse FUOTA status (col 2)
            if (fuota_status)
            {
                memcpy(target_mac_address, (uint8_t *)row[0], 16); // Copy target MAC (col 1)
                target_mac_address[16] = '\0';
                uint8_t src_route_path = 0;
                this->print_and_log("target_mac_address: (%s)\n", target_mac_address);

                std::queue<silenceND> temp_queue = MySqlDatabase::pathSrcRouteQueue; // Copy queue again (original unchanged)

                while (!temp_queue.empty())
                {
                    silenceND &router_mac_add = temp_queue.front(); // Get front queue element (meter record)

                    if (memcmp((uint8_t *)router_mac_add.meter_mac_address.data(), target_mac_address, 16) == 0)
                    {
                        src_route_path = 1;
                        auto qsize = this->silencedNDQueue.size(); // Check unsilence queue

                        if (qsize >= 500) // Queue full → drop oldest
                        {
                            this->print_and_log("HES data queue full, dropping oldest packet\n");
                            this->silencedNDQueue.pop();
                        }

                        // Queue for 9B unsilence command: path_data, path_length, hop_count
                        // Enqueue the exact path_record size rather than hop_count*8
                        this->silencedNDQueue.emplace(target_mac_address, 16,
                                                      router_mac_add.path_record.data(),
                                                      static_cast<uint8_t>(router_mac_add.path_record.size()),
                                                      router_mac_add.hop_count);

                        this->print_and_log("Queued destination_address %.*s, hop count: %d for (%.*s)\n",
                                            static_cast<int>(router_mac_add.path_record.size()), (char *)router_mac_add.path_record.data(),
                                            router_mac_add.hop_count,
                                            16, (char *)target_mac_address);
                        break; // Process first valid path only
                    }
                    temp_queue.pop(); // Remove processed meter from temporary queue
                }
                if (!src_route_path)
                {
                    this->print_and_log("path NOT found for (%s) in queue\n", target_mac_address);
                }
            }
        }
        mysql_free_result(result); // Cleanup unsilenced nodes results
    }
    return SUCCESS; // Scan completed
}

int MySqlDatabase::delete_node_from_db(uint8_t *meter_mac_address, char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buffer[512];
    snprintf(query_buffer, sizeof(query_buffer), "DELETE FROM unsilenced_nodes_for_fuota WHERE meter_mac_address = '%s' and gateway_id = '%s';", meter_mac_address, gateway_id);

    return this->execute_query(query_buffer);
}

int MySqlDatabase::delete_dlms_fuota_table(uint8_t *meter_mac_address, char *gateway_id, uint32_t req_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buffer[512];
    snprintf(query_buffer, sizeof(query_buffer), "DELETE FROM dlms_fuota_upload WHERE meter_mac_address = '%s' and gateway_id = '%s' and request_id = '%d';", meter_mac_address, gateway_id, req_id);

    return this->execute_query(query_buffer);
}

int MySqlDatabase::update_into_gateway_status_info(const uint8_t *str,
                                                   bool gateway_status,
                                                   uint8_t val1, uint8_t val2,
                                                   uint8_t val3)
{

    // Variables for parsing DCU identification from input string
    uint8_t gateway_type = 0; // DCU type (1 for PGWID:3C)

    uint8_t gateway_id[17] = {0}; // DCU ID buffer (16 bytes + null terminator)

    char query_buffer[1024] = {0}; // SQL query construction buffer

    std::string time_str;

    memcpy(gateway_id, str + 6, 16);

    gateway_id[16] = '\0';
    if (memcmp(str, "PGWID:3C", 8) == 0)
    {
        gateway_type = 1; // Set PGW type flag
    }

    if (gateway_status == Status::DISCONNECTED)
    {

        //  Get current timestamp from client
        Client::client_get_time(time_str, 2);

        // update dcu_status_info in DB
        sprintf(query_buffer,
                "UPDATE gateway_status_info SET last_disconnected_time = '%s' , "
                "status = %d WHERE gateway_id = '%s';",
                time_str.c_str(), 0,
                gateway_id); // Update: timestamp + active status

        // Execute UPDATE query
        if (this->execute_query(query_buffer) == FAILURE)
        {
            this->print_and_log(
                "Failed to execute INSERT query.\n"); // Note: Log says INSERT but
                                                      // it's UPDATE
            return FAILURE;
        }
        memset(query_buffer, 0, sizeof(query_buffer));

        snprintf(query_buffer, sizeof(query_buffer),
                 "INSERT INTO gateway_connection_log (gateway_id, "
                 "gateway_type,status_description,time_stamp,gsm_signal_strength,"
                 "gsm_modem_type,gateway_last_conn_state)"
                 "values ('%s','%d','%d', '%s','%d','%d','%d')",
                 gateway_id, gateway_type, 0, time_str.c_str(), 0, 0, 0);
        // execute
        if (this->execute_query(query_buffer) == FAILURE)
        {
            this->print_and_log("Failed to execute INSERT query.\n");
            return FAILURE;
        }
        return SUCCESS;
    }
    else if (gateway_status == Status::CONNECTED)
    {

        // MySQL result structures for SELECT query
        MYSQL_RES *result = nullptr;
        MYSQL_ROW row;

        // Query 1: Fetch ALL DCU records to check existence
        snprintf(query_buffer, sizeof(query_buffer),
                 "select gateway_id, gateway_type from gateway_status_info;");
        if (this->execute_query(query_buffer) == FAILURE)
        {
            this->print_and_log("Query executed Failed.\n");
            return FAILURE; // Exit on SELECT failure
        }

        // Store SELECT results for row iteration
        result = mysql_store_result(this->mysql);

        // Process each existing DCU record from database
        if (result != nullptr)
        {
            uint8_t gateway_id_from_db[17] = {0}; // DB DCU ID buffer
            uint8_t gateway_type_from_db = 0;     // DB DCU type

            while ((row = mysql_fetch_row(result)) != nullptr)
            {
                // Skip rows with NULL values
                if (!(row[0]) || !(row[1]))
                {
                    continue;
                }

                // Copy DCU ID from database row (column 0)
                memcpy(&gateway_id_from_db[0], (uint8_t *)row[0], 16);
                gateway_id_from_db[16] = '\0'; // Null-terminate for string comparison

                // Parse DCU type from database row (column 1)
                gateway_type_from_db = static_cast<uint8_t>(atoi(row[1]));

                // Match found: DCU ID + type identical
                if ((memcmp(gateway_id_from_db, gateway_id, 16) == 0) &&
                    (gateway_type_from_db == gateway_type))
                {
                    // Get current timestamp from client
                    Client::client_get_time(time_str, 2);

                    // Construct UPDATE query for matched DCU record
                    sprintf(query_buffer,
                            "UPDATE gateway_status_info SET last_connected_time = '%s' , "
                            "status = %d WHERE gateway_id = '%s';",
                            time_str.c_str(), 1,
                            gateway_id_from_db); // Update: timestamp + active status

                    // Execute UPDATE query
                    if (this->execute_query(query_buffer) == FAILURE)
                    {
                        this->print_and_log(
                            "Failed to execute INSERT query.\n"); // Note: Log says INSERT
                                                                  // but it's UPDATE
                        return FAILURE;
                    }
                    return SUCCESS; // Success: DCU status updated
                }
            }
            mysql_free_result(result); // Cleanup: Free result memory
            return FAILURE;            // No matching DCU found in loop
        }
    }

    // No results from SELECT query
    this->print_and_log("NO gateway_id found\n");
    return FAILURE; // DCU record doesn't exist
}

int MySqlDatabase::insert_into_gateway_status_info(const uint8_t *str)
{
    this->print_and_log("insert_into_gateway_status_info\n");

    uint8_t gateway_type = 0;      // GATEWAY type (1=PGW, 0=other)
    uint8_t gateway_id[17] = {0};  // GATEWAY ID buffer (16 bytes + null)
    char query_buffer[1024] = {0}; // SQL INSERT query buffer
    std::string time_str;          // Current timestamp buffer

    if (memcmp(str, "PGWID:3C", 8) == 0) // Check PGW type prefix
    {
        gateway_type = 1; // Set PGW type flag
    }
    memcpy(gateway_id, str + 6, 16); // Extract GATEWAY ID (offset 6, 16 bytes)
    gateway_id[16] = '\0';           // Null terminate GATEWAY ID

    Client::client_get_time(time_str, 2); // Get current timestamp "2025-12-06 11:33:45"
    snprintf(query_buffer, sizeof(query_buffer),
             "INSERT INTO gateway_status_info (gateway_id, gateway_type,status,last_connected_time)"
             "values ('%s','%d','%d', '%s')",
             gateway_id, gateway_type, 1, time_str.c_str()); // INSERT: ID, type, status=1, timestamp

    // execute
    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("Failed to execute INSERT query.\n");
        return FAILURE;
    }

    return SUCCESS; // New GATEWAY record successfully inserted
}

bool MySqlDatabase::insert_into_gateway_connection_log(const uint8_t *str, int val1, int val2, int val3)
{
    this->print_and_log("insert_into_gateway_status_info\n"); // Note: Log message mismatch (should be connection_log)

    uint8_t gateway_type = 0;      // GATEWAY type (1=PGW)
    uint8_t gateway_id[17] = {0};  // GATEWAY ID buffer
    char query_buffer[1024] = {0}; // SQL INSERT query buffer
    std::string time_str;

    if (memcmp(str, "PGWID:3C", 8) == 0) // Parse PGW type prefix
    {
        gateway_type = 1;
    }
    memcpy(gateway_id, str + 6, 16); // Extract GATEWAY ID from offset 6
    gateway_id[16] = '\0';

    Client::client_get_time(time_str, 2); // Get current timestamp
    snprintf(query_buffer, sizeof(query_buffer),
             "INSERT INTO gateway_connection_log (gateway_id, gateway_type,time_stamp,status_description,gsm_signal_strength,gsm_modem_type,gateway_last_conn_state)"
             "values ('%s','%d', '%s','%d','%d','%d','%d')",
             gateway_id, gateway_type, time_str.c_str(), 1, val3, val2, val1); // Log: ID,type,time,status,signal,modem,state

    // execute
    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("Failed to execute INSERT query.\n");
        return FAILURE;
    }
    return SUCCESS; // Connection event logged successfully
}

int MySqlDatabase::compare_schedule_time(const char *schedule_time_str, std::string current_time_str)
{
    this->print_and_log("Compare_schedule_time\n");
    struct tm sched_tm{};         // Scheduled time structure
    struct tm curr_tm{};          // Current time structure
    time_t sched_time, curr_time; // Epoch time values

    // Parse schedule time: "2025-12-05 10:15:30"
    if (strptime(schedule_time_str, "%Y-%m-%d %H:%M:%S", &sched_tm) == nullptr ||
        strptime(current_time_str.c_str(), "%Y-%m-%d %H:%M:%S", &curr_tm) == nullptr)
    {
        this->print_and_log("null pointer\n");
        return -1; // Parse error
    }

    sched_tm.tm_isdst = -1; // Ignore daylight savings
    curr_tm.tm_isdst = -1;

    sched_time = mktime(&sched_tm); // Convert scheduled time to epoch
    curr_time = mktime(&curr_tm);   // Convert current time to epoch

    double minutes_diff = difftime(curr_time, sched_time) / 60.0; // Minutes difference

    this->print_and_log("Schedule: %s\n", schedule_time_str);
    this->print_and_log("Current:  %s (%.1f min diff)\n", current_time_str.c_str(), minutes_diff);

    if (minutes_diff <= 30.0) // Within 30 minute resume window
    {
        this->print_and_log("✅ WITHIN 30min - RESUME FUOTA!\n");
        return SUCCESS; // Success - within 30min
    }
    else
    {
        this->print_and_log("⏰ TIME EXCEEDS TO RESUME FUOTA (>30min)\n");
        return FAILURE; // Too old
    }
}

int MySqlDatabase::get_nodes_info_from_src_route_network_db(std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query[256] = {0};

    snprintf(query, sizeof(query), "SELECT target_mac_address, hop_count, path FROM source_route_network WHERE gateway_id = '%s' AND disconnected_from_gateway = '0';", gateway_id);

    if (this->execute_query(query))
        return FAILURE;

    MYSQL_RES *result;
    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        result = mysql_store_result(this->mysql);
    }
    if (!result)
        return FAILURE;

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result)) != nullptr)
    {
        if (!(row[0]) || !(row[1]) || !(row[2]))
        {
            continue;
        }

        const char *mac_hex = row[0];
        int hop_count = atoi(row[1]);
        if (hop_count < 0 || hop_count > 8)
        {
            this->print_and_log("Invalid hop_count %d for MAC %s, skipping\n", hop_count, mac_hex);
            continue;
        }
        const char *path_hex = row[2];

        std::array<uint8_t, 8> mac = PullData::mac_from_hex(mac_hex);

        // Build path
        std::string hex_path(path_hex);
        std::vector<uint8_t> parsed_path;

        if (!PullData::extract_path(hex_path, hop_count, parsed_path))
        {
            this->print_and_log("Invalid path length for MAC %s\n", mac_hex);
            continue;
        }

        // Create or reference existing node
        NodeInfo &info = nodes_info[mac];
        info.node_mac_address = mac;
        // Store into primary_path
        info.primary_path.hop_count = hop_count;
        info.primary_path.path = std::move(parsed_path);

        this->print_and_log("Added node %s with %d hop ", mac_hex, info.primary_path.hop_count);

        this->print_and_log("Path:");
        for (uint8_t b : info.primary_path.path)
            this->print_and_log(" %02X", b);
        this->print_and_log("\n");
    }

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        mysql_free_result(result);
    }
    return SUCCESS;
}

int MySqlDatabase::get_alternate_path_for_node(NodeInfo &node, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node.node_mac_address, mac_hex);

    char query[256];
    snprintf(query, sizeof(query), "SELECT hop_count, path FROM alternate_source_route_network WHERE target_mac_address = '%s' and gateway_id = '%s' LIMIT 1;", mac_hex, gateway_id);

    if (this->execute_query(query))
        return FAILURE;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row;
    node.alternate_paths.clear(); // clear old list
    while ((row = mysql_fetch_row(res)) != nullptr)
    {
        if (!row || !row[0] || !row[1])
            continue;

        int hop_count = atoi(row[0]);
        if (hop_count < 0 || hop_count > 8)
        {
            this->print_and_log("Invalid hop_count %d, skipping\n", hop_count);
            continue;
        }
        const char *hex_path = row[1];

        PathInfo pi;
        pi.hop_count = hop_count;

        if (!PullData::extract_path(hex_path, hop_count, pi.path))
            continue;

        node.alternate_paths.push_back(pi);

        // Print the path
        this->print_and_log("Alternate path %d (hop_count=%d): ", node.alternate_paths.size(), hop_count);
        for (size_t i = 0; i < pi.path.size(); ++i)
        {
            this->print_and_log("%02X", pi.path[i]);
            if ((i + 1) % 4 == 0 && i + 1 < pi.path.size())
                this->print_and_log(" -> ");
        }
        this->print_and_log("\n");
    }

    mysql_free_result(res);

    return true;
}

std::vector<int> MySqlDatabase::get_last_hour_missing_ip_cycles_for_node(std::array<uint8_t, 8> node_mac_address, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::vector<int> missing_cycles;

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    // Compute current cycle and start cycle
    int hour = 0, minute = 0;
    std::time_t t = std::time(nullptr);
    std::tm *lt = std::localtime(&t);
    hour = lt->tm_hour;
    minute = lt->tm_min;

    int current_cycle = (hour * 4) + (minute / 15) + 1;
    int start_cycle = ((current_cycle - 4 + 96) % 96) + 1;

    std::string query = "SELECT nums.cycle_id FROM (SELECT n1.n + n2.n*10 + 1 AS cycle_id "
                        "FROM (SELECT 0 n UNION ALL SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3 "
                        "UNION ALL SELECT 4 UNION ALL SELECT 5 UNION ALL SELECT 6 UNION ALL SELECT 7 "
                        "UNION ALL SELECT 8 UNION ALL SELECT 9) n1, "
                        "(SELECT 0 n UNION ALL SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3 "
                        "UNION ALL SELECT 4 UNION ALL SELECT 5 UNION ALL SELECT 6 UNION ALL SELECT 7 "
                        "UNION ALL SELECT 8 UNION ALL SELECT 9) n2 "
                        "WHERE n1.n + n2.n*10 < 96) AS nums "
                        "LEFT JOIN dlms_ip_push_data d ON d.cycle_id = nums.cycle_id "
                        "AND d.meter_mac_address='" +
                        std::string(mac_hex) + "' " +
                        "AND d.updated_time >= NOW() - INTERVAL 1 HOUR "
                        "AND d.updated_time <= NOW() "
                        "WHERE (( " +
                        std::to_string(start_cycle) + " <= " + std::to_string(current_cycle) +
                        " AND nums.cycle_id BETWEEN " + std::to_string(start_cycle) + " AND " + std::to_string(current_cycle) + ") " +
                        "OR (" +
                        std::to_string(start_cycle) + " > " + std::to_string(current_cycle) +
                        " AND (nums.cycle_id >= " + std::to_string(start_cycle) + " OR nums.cycle_id <= " + std::to_string(current_cycle) + "))) " +
                        "AND d.cycle_id IS NULL "
                        "ORDER BY ((nums.cycle_id - " +
                        std::to_string(start_cycle) + " + 96) % 96);";

    if (this->execute_query(const_cast<char *>(query.c_str())))
        return missing_cycles;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return missing_cycles;

    std::vector<int> abs_cycles;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res)))
    {
        if (row[0])
        {
            if (abs_cycles.size() >= 4)
                break;
            int cycle = std::stoi(row[0]);
            abs_cycles.push_back(cycle);
            this->print_and_log("Missing cycle: %d\n", cycle);
        }
    }

    mysql_free_result(res);

    // Convert absolute to relative 0–3
    for (int cid : abs_cycles)
    {
        int relative = (current_cycle - cid + 96) % 96;
        if (relative >= 0 && relative <= 3)
        {
            missing_cycles.push_back(relative);
            this->print_and_log("Converted relative cycle: %d (from %d)\n", relative, cid);
        }
        else
        {
            this->print_and_log("Skipping relative cycle %d (from %d)\n", relative, cid);
        }
    }

    return missing_cycles;
}

bool MySqlDatabase::is_blp_available_last_hour(std::array<uint8_t, 8> node_mac_address, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    char query_buffer[1024];
    snprintf(query_buffer, sizeof(query_buffer), "SELECT CASE WHEN COUNT(DISTINCT cycle_id) = 0 THEN 0 ELSE 1 END AS result FROM dlms_block_load_push_profile WHERE meter_mac_address = '%s' AND last_download_time >= DATE_SUB(NOW(), INTERVAL 1 HOUR) AND (cycle_id %% 4) = 0;", mac_hex);

    if (this->execute_query(query_buffer))
        return false;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row = mysql_fetch_row(res);
    bool available = false;

    if (row && row[0])
        available = (std::stoi(row[0]) == 1);

    mysql_free_result(res);

    this->print_and_log("BLP last-hour available: %s\n", available ? "TRUE" : "FALSE");

    return available;
}

bool MySqlDatabase::is_dlp_available_previous_day(std::array<uint8_t, 8> node_mac_address, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    char query_buffer[1024];
    snprintf(query_buffer, sizeof(query_buffer), "SELECT CASE WHEN COUNT(*) = 0 THEN 0 ELSE 1 END AS result FROM dlms_daily_load_push_profile WHERE meter_mac_address = '%s' AND real_time_clock >= DATE_SUB(CURDATE(), INTERVAL 1 DAY) AND real_time_clock < CURDATE() LIMIT 1;", mac_hex);

    if (this->execute_query(query_buffer))
        return false;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row = mysql_fetch_row(res);
    bool available = false;

    if (row && row[0])
        available = (std::stoi(row[0]) == 1);

    mysql_free_result(res);

    this->print_and_log("DLP previous day available: %s\n", available ? "TRUE" : "FALSE");

    return available;
}

bool MySqlDatabase::is_bhp_available_previous_month(std::array<uint8_t, 8> node_mac_address, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    char query[1024];
    snprintf(query, sizeof(query), "SELECT CASE WHEN COUNT(*) = 0 THEN 0 ELSE 1 END AS result FROM dlms_history_data WHERE meter_mac_address = '%s' AND billing_date_import_mode >= DATE_FORMAT(CURRENT_DATE - INTERVAL 1 MONTH, '%%Y-%%m-01') AND billing_date_import_mode < DATE_FORMAT(CURRENT_DATE + INTERVAL 1 MONTH, '%%Y-%%m-01');", mac_hex);

    if (execute_query(query))
        return false;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row = mysql_fetch_row(res);
    bool available = false;

    if (row && row[0])
        available = (std::stoi(row[0]) == 1);

    mysql_free_result(res);

    this->print_and_log("BHP previous month available: %s\n", available ? "TRUE" : "FALSE");

    return available;
}

bool MySqlDatabase::is_nameplate_available(std::array<uint8_t, 8> node_mac_address)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    char query_buffer[512];
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT CASE WHEN COUNT(*) > 0 THEN 1 ELSE 0 END AS result FROM name_plate_data WHERE meter_mac_address = '%s' AND request_id = 0;",
             mac_hex);

    if (this->execute_query(query_buffer))
        return false;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row = mysql_fetch_row(res);
    bool available = false;

    if (row && row[0])
        available = (std::stoi(row[0]) == 1);

    mysql_free_result(res);

    this->print_and_log("Nameplate available: %s\n", available ? "TRUE" : "FALSE");

    if (!available)
        return false;

    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT CASE WHEN COUNT(*) > 0 THEN 1 ELSE 0 END AS result FROM meter_details WHERE meter_mac_address = '%s' AND meter_manufacture_name IS NOT NULL;",
             mac_hex);

    if (this->execute_query(query_buffer))
        return false;

    res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    row = mysql_fetch_row(res);
    bool manufacture_available = false;

    if (row && row[0])
        manufacture_available = (std::stoi(row[0]) == 1);

    mysql_free_result(res);

    this->print_and_log("Meter manufacture name available: %s\n",
                        manufacture_available ? "TRUE" : "FALSE");

    return manufacture_available;
}

bool MySqlDatabase::is_scalar_profile_available(std::array<uint8_t, 8> node_mac_address)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    (void)node_mac_address;
    return true;
}

bool MySqlDatabase::is_node_silenced(std::array<uint8_t, 8> node_mac_address, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    char query_buffer[512];
    snprintf(query_buffer, sizeof(query_buffer), "SELECT CASE WHEN COUNT(*) = 0 THEN 0 ELSE 1 END AS result FROM unsilenced_nodes_for_fuota WHERE meter_mac_address = '%s' and gateway_id = '%s';", mac_hex, gateway_id);

    if (this->execute_query(query_buffer))
        return false;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row = mysql_fetch_row(res);
    bool silenced = false;

    if (row && row[0])
        silenced = (std::stoi(row[0]) == 1);

    mysql_free_result(res);

    this->print_and_log("Node unsilenced: %s\n", silenced ? "TRUE" : "FALSE");

    return silenced;
}

int MySqlDatabase::is_ifv_available_for_node(std::array<uint8_t, 8> node_mac_address, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    // ---- First query: check rf_module_internal_fw_version ----
    char query_buffer[512];
    snprintf(query_buffer, sizeof(query_buffer), "SELECT rf_module_internal_fw_version FROM meter_details WHERE meter_mac_address = '%s';", mac_hex);

    if (this->execute_query(query_buffer))
        return FAILURE;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return FAILURE;

    MYSQL_ROW row = mysql_fetch_row(res);

    int result = 0;
    if (!row)
    {
        // row not present
        result = 2;
    }
    else if (row[0] == nullptr)
    {
        // row present but NULL
        result = 0;
    }
    else
    {
        // row present and has value
        result = 1;
    }

    mysql_free_result(res);

    // ---- Second query: check for FUOTA upload with status 21 and error 5 ----
    char query_buffer2[512];
    snprintf(query_buffer2, sizeof(query_buffer2),
             "SELECT * FROM dlms_fuota_upload WHERE upload_status = '21' AND error_code = '5' AND meter_mac_address = '%s';",
             mac_hex);

    if (this->execute_query(query_buffer2) == 0) // query succeeded
    {
        MYSQL_RES *res2 = mysql_store_result(this->mysql);
        if (res2)
        {
            MYSQL_ROW row2 = mysql_fetch_row(res2);
            if (row2)
            {
                // Row exists → override result to 0 and return
                result = 0;

                mysql_free_result(res2);
                this->print_and_log("FUOTA upload with status 21 and error 5 found, returning 0\n");
                return result;
            }
            // No row found → keep original result (do not override)
            mysql_free_result(res2);
        }
        else
        {
            this->print_and_log("mysql_store_result failed for second query\n");
        }
    }
    else
    {
        this->print_and_log("Second query execution failed\n");
    }

    // Final log (result remains from first query unless overridden)
    this->print_and_log("IFV available: %s\n", result ? "TRUE" : "FALSE");
    return result;
}

int MySqlDatabase::is_meter_fv_available_for_node(std::array<uint8_t, 8> node_mac_address, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    // ---- First query: check rf_module_internal_fw_version ----
    char query_buffer[512];
    snprintf(query_buffer, sizeof(query_buffer), "select *from dlms_meter_fuota_upload where upload_status = '21' and error_code = '5' and meter_mac_address = '%s';", mac_hex);

    if (this->execute_query(query_buffer))
        return FAILURE;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return FAILURE;

    MYSQL_ROW row = mysql_fetch_row(res);

    int result = 0;
    if (!row)
    {
        // row not present
        result = 0;
    }
    else if (row[0] == nullptr)
    {
        // row present but NULL
        result = 0;
    }
    else
    {
        // row present and has value
        result = 1;
    }

    mysql_free_result(res);

    // Final log (result remains from first query unless overridden)
    this->print_and_log("Meter fuota failed during MFV PULL: %s\n", result ? "TRUE" : "FALSE");
    return result;
}

int MySqlDatabase::delete_node_from_unsilence_nodes_from_fuota(std::array<uint8_t, 8> node_mac_address, const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    char query_buffer[512];
    snprintf(query_buffer, sizeof(query_buffer), "DELETE FROM unsilenced_nodes_for_fuota WHERE meter_mac_address = '%s' and gateway_id = '%s';", mac_hex, gateway_id);

    return this->execute_query(query_buffer);
}

int MySqlDatabase::insert_name_plate_data(std::array<uint8_t, 8> node_mac_address, const char *gateway_id, PacketBuffer<DlmsRecordMap> *name_plate_data)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buf[4096] = {0};
    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    const DlmsRecordMap &rec = name_plate_data->profile_data;

    if (this->dlms_parameter_config_data_available != 7)
    {
        auto meter_serial_number = DlmsValueExtractor::get_octet_string(rec, 0x00);
        std::string meter_serial_number_str(meter_serial_number.begin(), meter_serial_number.end());

        auto device_id = DlmsValueExtractor::get_octet_string(rec, 0x01);
        std::string device_id_str(device_id.begin(), device_id.end());

        auto manufacturer_name = DlmsValueExtractor::get_octet_string(rec, 0x02);
        std::string manufacturer_name_str(manufacturer_name.begin(), manufacturer_name.end());

        auto firmware_version = DlmsValueExtractor::get_octet_string(rec, 0x03);
        std::string firmware_version_str(firmware_version.begin(), firmware_version.end());

        uint32_t meter_type = static_cast<uint32_t>(DlmsValueExtractor::get_numeric_or_default(rec, 0x04, 0.0)) / 6; // Convert from phase count to meter type (1=single, 2=three, etc.)

        auto meter_category = DlmsValueExtractor::get_octet_string(rec, 0x05);
        std::string meter_category_str(meter_category.begin(), meter_category.end());

        auto current_rating = DlmsValueExtractor::get_octet_string(rec, 0x06);
        std::string current_rating_str(current_rating.begin(), current_rating.end());

        uint32_t meter_year_of_manufacture = static_cast<uint32_t>(DlmsValueExtractor::get_numeric_or_default(rec, 0x07, 0.0));

        // Rest of the function remains the same...
        snprintf(query_buf, sizeof(query_buf),
                 "INSERT INTO name_plate_data(meter_serial_number, meter_mac_address, gateway_id, device_id, manufacturer_name, firmware_version_for_meter, meter_type, category, current_rating, meter_manufacture_year, last_download_time, push_alaram) VALUES('%s','%s','%s','%s','%s','%s',%d,'%s','%s',%d,'%s',%d);",
                 meter_serial_number_str.c_str(),
                 mac_hex,
                 gateway_id,
                 device_id_str.c_str(),
                 manufacturer_name_str.c_str(),
                 firmware_version_str.c_str(),
                 meter_type,
                 meter_category_str.c_str(),
                 current_rating_str.c_str(),
                 meter_year_of_manufacture,
                 this->now().c_str(),
                 0);
        if (execute_query(query_buf) == FAILURE)
        {
            return FAILURE;
        }

        // Check if meter_details entry exists
        memset(query_buf, 0, sizeof(query_buf));
        snprintf(query_buf, sizeof(query_buf), "SELECT COUNT(*) FROM meter_details WHERE meter_mac_address = '%s' AND gateway_id = '%s';", mac_hex, gateway_id);

        if (this->execute_query(query_buf) == FAILURE)
        {
            return FAILURE;
        }

        MYSQL_RES *result = mysql_store_result(this->mysql);
        if (result == nullptr)
        {
            return FAILURE;
        }

        MYSQL_ROW row = mysql_fetch_row(result);
        bool record_exists = false;

        if (row && row[0])
        {
            int count = atoi(row[0]);
            record_exists = (count > 0);
        }

        mysql_free_result(result);

        memset(query_buf, 0, sizeof(query_buf));

        if (record_exists)
        {
            this->print_and_log("Updating meter_details for MAC: %s\n", mac_hex);
            snprintf(query_buf, sizeof(query_buf), "UPDATE meter_details SET gateway_id='%s', meter_mac_address='%s', device_id='%s', meter_manufacture_name='%s', meter_firmware_version='%s', meter_phase='%d', category='%s', current_rating='%s', manufacture_year='%d', last_download_time='%s' WHERE meter_address ='%s';",
                     gateway_id,
                     mac_hex,
                     device_id_str.c_str(),
                     manufacturer_name_str.c_str(),
                     firmware_version_str.c_str(),
                     meter_type,
                     meter_category_str.c_str(),
                     current_rating_str.c_str(),
                     meter_year_of_manufacture,
                     this->now().c_str(),
                     &mac_hex[8]);
        }
        else
        {
            snprintf(query_buf, sizeof(query_buf), "INSERT INTO meter_details(gateway_id, meter_mac_address, meter_address, device_id, meter_manufacture_name, meter_firmware_version, meter_phase, category, current_rating, manufacture_year, last_download_time) VALUES ('%s','%s','%s','%s','%s','%s','%d','%s','%s','%d','%s')",
                     gateway_id,
                     mac_hex,
                     meter_serial_number_str.c_str(),
                     device_id_str.c_str(),
                     manufacturer_name_str.c_str(),
                     firmware_version_str.c_str(),
                     meter_type,
                     meter_category_str.c_str(),
                     current_rating_str.c_str(),
                     meter_year_of_manufacture,
                     this->now().c_str());
        }
    }
    else
    {
        auto meter_serial_number = DlmsValueExtractor::get_octet_string(rec, 0x00);
        std::string meter_serial_number_str(meter_serial_number.begin(), meter_serial_number.end());

        auto device_id = DlmsValueExtractor::get_octet_string(rec, 0x01);
        std::string device_id_str(device_id.begin(), device_id.end());

        auto manufacturer_name = DlmsValueExtractor::get_octet_string(rec, 0x02);
        std::string manufacturer_name_str(manufacturer_name.begin(), manufacturer_name.end());

        auto firmware_version = DlmsValueExtractor::get_octet_string(rec, 0x08);
        std::string firmware_version_str(firmware_version.begin(), firmware_version.end());

        uint32_t meter_type = static_cast<uint32_t>(DlmsValueExtractor::get_numeric_or_default(rec, 0x04, 0.0)) / 6; // Convert from phase count to meter type (1=single, 2=three, etc.)

        auto meter_category = DlmsValueExtractor::get_octet_string(rec, 0x05);
        std::string meter_category_str(meter_category.begin(), meter_category.end());

        auto current_rating = DlmsValueExtractor::get_octet_string(rec, 0x06);
        std::string current_rating_str(current_rating.begin(), current_rating.end());

        uint32_t meter_year_of_manufacture = static_cast<uint32_t>(DlmsValueExtractor::get_numeric_or_default(rec, 0x07, 0.0));

        // Rest of the function remains the same...
        snprintf(query_buf, sizeof(query_buf),
                 "INSERT INTO name_plate_data(meter_serial_number, meter_mac_address, gateway_id, device_id, manufacturer_name, firmware_version_for_meter, meter_type, category, current_rating, meter_manufacture_year, last_download_time, push_alaram) VALUES('%s','%s','%s','%s','%s','%s',%d,'%s','%s',%d,'%s',%d);",
                 meter_serial_number_str.c_str(),
                 mac_hex,
                 gateway_id,
                 device_id_str.c_str(),
                 manufacturer_name_str.c_str(),
                 firmware_version_str.c_str(),
                 meter_type,
                 meter_category_str.c_str(),
                 current_rating_str.c_str(),
                 meter_year_of_manufacture,
                 this->now().c_str(),
                 0);

        if (execute_query(query_buf) == FAILURE)
        {
            return FAILURE;
        }

        // Check if meter_details entry exists
        memset(query_buf, 0, sizeof(query_buf));
        snprintf(query_buf, sizeof(query_buf), "SELECT COUNT(*) FROM meter_details WHERE meter_mac_address = '%s' AND gateway_id = '%s';", mac_hex, gateway_id);

        if (this->execute_query(query_buf) == FAILURE)
        {
            return FAILURE;
        }

        MYSQL_RES *result = mysql_store_result(this->mysql);
        if (result == nullptr)
        {
            return FAILURE;
        }

        MYSQL_ROW row = mysql_fetch_row(result);
        bool record_exists = false;

        if (row && row[0])
        {
            int count = atoi(row[0]);
            record_exists = (count > 0);
        }

        mysql_free_result(result);

        memset(query_buf, 0, sizeof(query_buf));

        if (record_exists)
        {
            this->print_and_log("Updating meter_details for MAC: %s\n", mac_hex);
            snprintf(query_buf, sizeof(query_buf), "UPDATE meter_details SET gateway_id='%s', meter_mac_address='%s', device_id='%s', meter_manufacture_name='%s', meter_firmware_version='%s', meter_phase='%d', category='%s', current_rating='%s', manufacture_year='%d', last_download_time='%s' WHERE meter_address ='%s';",
                     gateway_id,
                     mac_hex,
                     device_id_str.c_str(),
                     manufacturer_name_str.c_str(),
                     firmware_version_str.c_str(),
                     meter_type,
                     meter_category_str.c_str(),
                     current_rating_str.c_str(),
                     meter_year_of_manufacture,
                     this->now().c_str(),
                     &mac_hex[8]);
        }
        else
        {
            snprintf(query_buf, sizeof(query_buf), "INSERT INTO meter_details(gateway_id, meter_mac_address, meter_address, device_id, meter_manufacture_name, meter_firmware_version, meter_phase, category, current_rating, manufacture_year, last_download_time) VALUES ('%s','%s','%s','%s','%s','%s','%d','%s','%s','%d','%s')",
                     gateway_id,
                     mac_hex,
                     meter_serial_number_str.c_str(),
                     device_id_str.c_str(),
                     manufacturer_name_str.c_str(),
                     firmware_version_str.c_str(),
                     meter_type,
                     meter_category_str.c_str(),
                     current_rating_str.c_str(),
                     meter_year_of_manufacture,
                     this->now().c_str());
        }
    }

    return this->execute_query(query_buf);
}

int MySqlDatabase::calculate_cycle_id_for_block_load(void)
{
    std::time_t now = std::time(nullptr);
    std::tm local_time{};

    localtime_r(&now, &local_time); // thread-safe

    int hour = local_time.tm_hour; // 0–23

    return (hour * 4) + 4;
}

int MySqlDatabase::calculate_cycle_id(int subtract_cycles)
{
    // sanitize input (expected 0..3)
    if (subtract_cycles < 0 || subtract_cycles > 3)
        subtract_cycles = 0;

    // subtract_cycles represents how many 15-minute intervals to go back
    const std::time_t seconds_to_subtract = static_cast<std::time_t>(subtract_cycles) * 15 * 60;

    std::time_t now = std::time(nullptr);

    // apply subtraction
    now -= seconds_to_subtract;

    std::tm local_time{};
    localtime_r(&now, &local_time);

    int hour = local_time.tm_hour;  // 0–23
    int minute = local_time.tm_min; // 0–59

    int total_minutes = hour * 60 + minute;

    // Round to the nearest 15-minute cycle
    // Add tolerance = 5 minutes before dividing.
    int cycle = (total_minutes + 5) / 15;

    // convert 0–95 → 1–96
    int cycle_id = cycle + 1;

    if (cycle_id < 1)
        cycle_id = 96;
    else if (cycle_id > 96)
        cycle_id = ((cycle_id - 1) % 96) + 1;

    return cycle_id;
}

std::string MySqlDatabase::format_timestamp(uint32_t hex_timestamp)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    this->print_and_log("Hex timestamp: 0x%08X\n", hex_timestamp);

    time_t unix_time = static_cast<time_t>(hex_timestamp);

    std::tm *timeinfo = std::localtime(&unix_time);
    if (!timeinfo)
    {
        this->print_and_log("[ERROR] std::localtime() failed - invalid timestamp\n");
        return "1970-01-01 00:00:00"; // Fallback
    }

    char buffer[32];
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", timeinfo) == 0)
    {
        this->print_and_log("[ERROR] strftime() failed\n");
        return "Format failed";
    }

    std::string result(buffer);
    return result;
}

std::string MySqlDatabase::parse_dlms_date_time(const uint8_t *data, size_t len)
{
    if (!data || len < 7)
    {
        this->print_and_log("DT RAW: <invalid input len=%zu>\n", len);
        return "2000-01-01 00:00";
    }

    uint16_t year = (static_cast<uint16_t>(data[0]) << 8) | data[1];
    uint8_t month = data[2];
    uint8_t day = data[3];
    uint8_t hour = data[5];
    uint8_t minute = data[6];

    if (year == 0xFFFF || year == 0)
        year = 2000;
    if (month == 0xFF || month == 0)
        month = 1;
    if (day == 0xFF || day == 0)
        day = 1;
    if (hour == 0xFF)
        hour = 0;
    if (minute == 0xFF)
        minute = 0;

    char out[32];
    snprintf(out, sizeof(out), "%04u-%02u-%02u %02u:%02u",
             static_cast<unsigned>(year),
             static_cast<unsigned>(month),
             static_cast<unsigned>(day),
             static_cast<unsigned>(hour),
             static_cast<unsigned>(minute));

    return std::string(out);
}
std::string MySqlDatabase::parse_dlms_date_time_with_sec(const uint8_t *data, size_t len)
{
    if (!data || len < 8)
    {
        this->print_and_log("DT RAW: <invalid input len=%zu>\n", len);
        return "2000-01-01 00:00:00";
    }

    uint16_t year = (static_cast<uint16_t>(data[0]) << 8) | data[1];
    uint8_t month = data[2];
    uint8_t day = data[3];
    uint8_t hour = data[5];
    uint8_t minute = data[6];
    uint8_t second = data[7];

    if (year == 0xFFFF || year == 0)
        year = 2000;
    if (month == 0xFF || month == 0)
        month = 1;
    if (day == 0xFF || day == 0)
        day = 1;
    if (hour == 0xFF)
        hour = 0;
    if (minute == 0xFF)
        minute = 0;
    if (second == 0xFF)
        second = 0;

    char out[40];
    snprintf(out, sizeof(out), "%04u-%02u-%02u %02u:%02u:%02u",
             static_cast<unsigned>(year),
             static_cast<unsigned>(month),
             static_cast<unsigned>(day),
             static_cast<unsigned>(hour),
             static_cast<unsigned>(minute),
             static_cast<unsigned>(second));

    this->print_and_log("Parsed DLMS DateTime: %s\n", out);

    return std::string(out);
}

int MySqlDatabase::insert_instantaneous_parameters_profile_data(std::array<uint8_t, 8> node_mac_address, const char *gateway_id, int cycle, PacketBuffer<DlmsRecordMap> &instantaneous_profile, bool push_status)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buf[4096] = {0};
    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);
    std::string meter_serial_no(&mac_hex[8], 8);

    std::string meter_rtc_time;
    const DlmsRecordMap &rec = instantaneous_profile.profile_data;
    auto rtc_value = DlmsValueExtractor::get_value(rec, 0x00);
    if (rtc_value.has_value() && (rtc_value->type == DLMS_DATA_TYPE_OCTET_STRING))
    {
        auto ip_rct = DlmsValueExtractor::get_octet_string(rec, 0x00);
        meter_rtc_time = parse_dlms_date_time(ip_rct.data(), ip_rct.size());
    }
    else
    {
        auto rtc_raw = DlmsValueExtractor::get_numeric_or_default(rec, 0x00);
        rtc_raw -= SECONDS_5H30M;
        meter_rtc_time = format_timestamp(static_cast<uint32_t>(rtc_raw));
    }
    float voltage = DlmsValueExtractor::get_numeric_or_default(rec, IP_VOLTAGE) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_VOLTAGE));
    float phase_current = DlmsValueExtractor::get_numeric_or_default(rec, 0x02) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_PHASE_CURRENT));
    float neutral_current = DlmsValueExtractor::get_numeric_or_default(rec, 0x03) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_NEUTRAL_CURRENT));
    float signed_powerfactor = DlmsValueExtractor::get_numeric_or_default(rec, 0x04) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_SIGNED_POWER_FACTOR));
    float frequency = DlmsValueExtractor::get_numeric_or_default(rec, 0x05) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_FREQUENCY));
    float apparent_power_kva = DlmsValueExtractor::get_numeric_or_default(rec, 0x06) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_APPARENT_POWER));
    float active_power_kw = DlmsValueExtractor::get_numeric_or_default(rec, 0x07) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_ACTIVE_POWER));
    float cum_energy_kwh_import = DlmsValueExtractor::get_numeric_or_default(rec, 0x08) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_CUMULATIVE_ENERGY_IMPORT_KWH));
    float cum_energy_kvah_import = DlmsValueExtractor::get_numeric_or_default(rec, 0x09) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_CUMULATIVE_ENERGY_IMPORT_KVAH));
    float maximum_demand_kw = DlmsValueExtractor::get_numeric_or_default(rec, 0x0A) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_MAXIMUM_DEMAND_KW));

    auto md_kw_octet = DlmsValueExtractor::get_octet_string(rec, 0x0B);
    std::string md_kw_datetime = parse_dlms_date_time(md_kw_octet.data(), md_kw_octet.size());

    float maximum_demand_kva = DlmsValueExtractor::get_numeric_or_default(rec, 0x0C) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_MAXIMUM_DEMAND_KVA));

    auto md_kva_octet = DlmsValueExtractor::get_octet_string(rec, 0x0D);
    std::string md_kva_datetime = parse_dlms_date_time(md_kva_octet.data(), md_kva_octet.size());

    float cum_power_on_duration = DlmsValueExtractor::get_numeric_or_default(rec, 0x0E) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_CUMULATIVE_POWER_ON));
    float cum_tamper_count = DlmsValueExtractor::get_numeric_or_default(rec, 0x0F) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_CUMULATIVE_TAMPER_COUNT));
    float cum_billing_count = DlmsValueExtractor::get_numeric_or_default(rec, 0x10) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_CUMULATIVE_BILLING_COUNT));
    float cum_programming_count = DlmsValueExtractor::get_numeric_or_default(rec, 0x11) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_CUMULATIVE_PROGRAMMING_COUNT));
    float cum_energy_kwh_export = DlmsValueExtractor::get_numeric_or_default(rec, 0x12) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_CUMULATIVE_ENERGY_EXPORT_KWH));
    float cum_energy_kvah_export = DlmsValueExtractor::get_numeric_or_default(rec, 0x13) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_CUMULATIVE_ENERGY_EXPORT_KVAH));
    bool loadlimit_function_sts = DlmsValueExtractor::get_bool(rec, 0x14, false);
    float loadlimit_value_kw = DlmsValueExtractor::get_numeric_or_default(rec, 0x15) * convertScalar(getScalarValue(meter_serial_no, "0100", IP_LOAD_LIMIT_VALUE_KW));

    // Rest of SQL query...
    snprintf(query_buf, sizeof(query_buf),
             "INSERT INTO dlms_ip_push_data("
             "meter_serial_number,meter_mac_address,gateway_id,meter_rtc_time,"
             "voltage,phase_current,neutral_current,signed_powerfactor,frequency,"
             "apparent_power_kva,active_power_kw,cum_energy_kwh_import,cum_energy_kvah_import,"
             "maximum_demand_kw,md_kw_datetime,maximum_demand_kva,md_kva_datetime,"
             "cum_power_on_duration,cum_tamper_count,cum_billing_count,cum_programming_count,"
             "cum_energy_kwh_export,cum_energy_kvah_export,loadlimit_function_sts,loadlimit_value_kw,"
             "last_download_time,cycle_id,push_alaram,error_code) "
             "VALUES('%s', '%s', '%s', '%s', %.2f, %.2f, %.2f, %.2f, %.2f, %.2f, %.2f, %.2f, %.2f,"
             "%.2f, '%s', %.2f, '%s', %.2f, %.2f, %.2f, %.2f, %.2f, %.2f, %d, %.2f, '%s',%d, %d, %d);",

             &mac_hex[8], mac_hex, gateway_id, meter_rtc_time.c_str(),
             voltage, phase_current, neutral_current, signed_powerfactor, frequency,
             apparent_power_kva, active_power_kw, cum_energy_kwh_import, cum_energy_kvah_import,
             maximum_demand_kw, md_kw_datetime.c_str(),
             maximum_demand_kva, md_kva_datetime.c_str(),
             cum_power_on_duration, cum_tamper_count, cum_billing_count, cum_programming_count,
             cum_energy_kwh_export, cum_energy_kvah_export,
             loadlimit_function_sts ? 1 : 0, loadlimit_value_kw,
             this->now().c_str(), cycle, push_status ? 1 : 0, push_status ? 1 : 0);

    if (execute_query(query_buf) == SUCCESS)
    {
        int freq_val = 0;
        int8_t frequency_offset = 0;
        int16_t temperature = 0;
        uint32_t tdc = 0u;

        int8_t rssi = static_cast<int8_t>(DlmsValueExtractor::get_numeric_or_default(rec, 0xF0));        // RSSI
        int8_t noise_floor = static_cast<int8_t>(DlmsValueExtractor::get_numeric_or_default(rec, 0xF2)); // Noise Floor

        // Frequency Offset
        {
            frequency_offset = static_cast<int8_t>(DlmsValueExtractor::get_numeric_or_default(rec, 0xF1));
            freq_val = (static_cast<int>(frequency_offset) * 25000) / 64;
        }

        // TDC
        {
            uint32_t raw = static_cast<uint32_t>(DlmsValueExtractor::get_numeric_or_default(rec, 0xF3));
            tdc = ((raw & 0x000000FFu) << 24) |
                  ((raw & 0x0000FF00u) << 8) |
                  ((raw & 0x00FF0000u) >> 8) |
                  ((raw & 0xFF000000u) >> 24);
        }

        // Temperature
        {
            uint16_t raw = static_cast<uint16_t>(DlmsValueExtractor::get_numeric_or_default(rec, 0xF4));
            uint16_t swapped = static_cast<uint16_t>((raw >> 8) | (raw << 8));
            temperature = static_cast<int16_t>(swapped);
        }

        memset(query_buf, 0, sizeof(query_buf));

        snprintf(query_buf, sizeof(query_buf), "INSERT INTO rf_param_info(gateway_id,meter_mac_address,meter_sl_no,frequency_offset,frequency_last_download_time,meter_rtc_time,rssi_value,noise_floor,temprature,tdc) VALUES('%s', '%s', '%s', %d, '%s', '%s', %d, %d, %d, %u);",
                 gateway_id,
                 mac_hex,
                 &mac_hex[8],
                 freq_val,
                 this->now().c_str(),
                 meter_rtc_time.c_str(),
                 rssi,
                 noise_floor,
                 temperature,
                 tdc);

        return execute_query(query_buf);
    }

    return FAILURE;
}

int MySqlDatabase::insert_daily_load_profile_data(std::array<uint8_t, 8> node_mac_address, const char *gateway_id, PacketBuffer<DlmsRecordMap> &daily_load_profile, bool push_status)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buf[4096] = {0};

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);
    std::string meter_serial_no(&mac_hex[8], 8);

    const DlmsRecordMap &rec = daily_load_profile.profile_data;

    auto rtc_raw = DlmsValueExtractor::get_numeric_or_default(rec, 0x00);
    rtc_raw -= SECONDS_5H30M;
    std::string meter_rtc_time = format_timestamp(static_cast<uint32_t>(rtc_raw));
    float cum_energy_kwh_export = DlmsValueExtractor::get_numeric_or_default(rec, 0x01) * convertScalar(getScalarValue(meter_serial_no, "0300", DLP_CUMULATIVE_ENERGY_EXPORT_KWH));
    float cum_energy_kvah_export = DlmsValueExtractor::get_numeric_or_default(rec, 0x02) * convertScalar(getScalarValue(meter_serial_no, "0300", DLP_CUMULATIVE_ENERGY_EXPORT_KVAH));
    float cum_energy_kwh_import = DlmsValueExtractor::get_numeric_or_default(rec, 0x03) * convertScalar(getScalarValue(meter_serial_no, "0300", DLP_CUMULATIVE_ENERGY_IMPORT_KWH));
    float cum_energy_kvah_import = DlmsValueExtractor::get_numeric_or_default(rec, 0x04) * convertScalar(getScalarValue(meter_serial_no, "0300", DLP_CUMULATIVE_ENERGY_IMPORT_KVAH));

    snprintf(query_buf, sizeof(query_buf), "INSERT INTO dlms_daily_load_push_profile(meter_mac_address,meter_serial_number,gateway_id,real_time_clock, cum_energy_kwh_export,cum_energy_kvah_export,cum_energy_kwh_import,cum_energy_kvah_import,last_download_time,push_alaram,error_code) VALUES('%s','%s','%s','%s',%.3f,%.3f,%.3f,%.3f,'%s',%d,%d);",

             /* meter_mac_address    */ mac_hex,
             /* meter_serial_number  */ &mac_hex[8],
             /* gateway_id               */ gateway_id,
             /* real_time_clock      */ meter_rtc_time.c_str(),

             /* export kWh           */ cum_energy_kwh_export,
             /* export kVAh          */ cum_energy_kvah_export,
             /* import kWh           */ cum_energy_kwh_import,
             /* import kVAh          */ cum_energy_kvah_import,

             /* last_download_time   */ this->now().c_str(),
             /* push_alarm           */ push_status ? 1 : 0,
             /* error_code           */ push_status ? 1 : 0);

    return execute_query(query_buf);
}

int MySqlDatabase::insert_daily_load_profile_data_on_empty_object(std::array<uint8_t, 8> node_mac_address, const char *gateway_id, PacketBuffer<DlmsRecordMap> &daily_load_profile, bool push_status)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buf[4096] = {0};

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);
    std::string meter_serial_no(&mac_hex[8], 8);

    snprintf(query_buf,
             sizeof(query_buf),
             "INSERT INTO dlms_daily_load_push_profile "
             "(meter_mac_address, meter_serial_number, gateway_id, "
             "real_time_clock, remark, push_alaram ) "
             "VALUES "
             "('%s', '%s', '%s', NOW(), '0128', 0);",

             mac_hex,
             &mac_hex[8],
             gateway_id);

    return execute_query(query_buf);
}

int MySqlDatabase::insert_block_load_profile_data(std::array<uint8_t, 8> node_mac_address, const char *gateway_id, int cycle_id, PacketBufferBlockLoad &block_load_buffer, bool push_status)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);
    std::string meter_serial_no(&mac_hex[8], 8);

    int ret = 0;

    for (const auto &profile : block_load_buffer.profiles_data)
    {
        this->print_and_log("Inserting Block Load Data to db of profile\n");
        char query_buf[4096] = {0};

        auto rtc_raw = DlmsValueExtractor::get_numeric_or_default(profile, 0x00);
        rtc_raw -= SECONDS_5H30M;
        std::string meter_rtc_time = format_timestamp(static_cast<uint32_t>(rtc_raw));

        float avg_voltage = DlmsValueExtractor::get_numeric_or_default(profile, 0x01) * convertScalar(getScalarValue(meter_serial_no, "0400", BLP_AVERAGE_VOLTAGE));
        float imp_kwh = DlmsValueExtractor::get_numeric_or_default(profile, 0x02) * convertScalar(getScalarValue(meter_serial_no, "0400", BLP_BLOCK_ENERGY_IMPORT_KWH));
        float imp_kvah = DlmsValueExtractor::get_numeric_or_default(profile, 0x03) * convertScalar(getScalarValue(meter_serial_no, "0400", BLP_BLOCK_ENERGY_IMPORT_KVAH));
        float exp_kwh = DlmsValueExtractor::get_numeric_or_default(profile, 0x04) * convertScalar(getScalarValue(meter_serial_no, "0400", BLP_BLOCK_ENERGY_EXPORT_KWH));
        float exp_kvah = DlmsValueExtractor::get_numeric_or_default(profile, 0x05) * convertScalar(getScalarValue(meter_serial_no, "0400", BLP_BLOCK_ENERGY_EXPORT_KVAH));
        // float avg_current = static_cast<float>(profile.average_current.data) * convertScalar(getScalarValue(meter_serial_no, "0400", BLP_AVERAGE_CURRENT));

        snprintf(query_buf, sizeof(query_buf),
                 "INSERT INTO dlms_block_load_push_profile(meter_mac_address,meter_serial_number,gateway_id,real_time_clock,average_voltage,block_energy_kwh_import,block_energy_kvah_import,block_energy_kwh_export,block_energy_kvah_export,last_download_time,cycle_id,push_alaram,error_code) VALUES('%s','%s','%s','%s',%.2f,%.3f,%.3f,%.3f,%.3f,'%s',%d,%d,%d);",

                 /* meter_mac_address   */ mac_hex,
                 /* meter_serial_number */ &mac_hex[8],
                 /* gateway_id              */ gateway_id,
                 /* rtc time            */ meter_rtc_time.c_str(),

                 /* avg voltage         */ avg_voltage,
                 /* import kWh          */ imp_kwh,
                 /* import kVAh         */ imp_kvah,
                 /* export kWh          */ exp_kwh,
                 /* export kVAh         */ exp_kvah,

                 /* last_download_time  */ this->now().c_str(),
                 /* cycle_id            */ cycle_id,
                 /* push_alarm          */ push_status ? 1 : 0,
                 /* error_code          */ push_status ? 1 : 0);

        ret = execute_query(query_buf);

        if (ret != 0)
        {
            this->print_and_log("Block load insert failed\n");
            return ret;
        }
    }

    return 0;
}

int MySqlDatabase::insert_billing_history_profile_data(std::array<uint8_t, 8> node_mac_address, const char *gateway_id, PacketBuffer<DlmsRecordMap> &billing_history, bool push_status)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);
    std::string meter_serial_no(&mac_hex[8], 8);

    char query_buf[4096] = {0};

    const DlmsRecordMap &rec = billing_history.profile_data;

    auto billing_date = DlmsValueExtractor::get_octet_string(rec, 0x00);
    std::string billing_date_import_mode = parse_dlms_date_time(billing_date.data(), billing_date.size());

    float average_pwr_factor = DlmsValueExtractor::get_numeric_or_default(rec, 0x01) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_AVERAGE_POWER_FACTOR_FOR_BILLING_PERIOD));
    float cumulative_energy_import_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x02) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_IMPORT_KWH));
    float cumulative_energy_TZ1_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x03) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ1_KWH));
    float cumulative_energy_TZ2_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x04) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ2_KWH));
    float cumulative_energy_TZ3_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x05) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ3_KWH));
    float cumulative_energy_TZ4_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x06) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ4_KWH));
    float cumulative_energy_TZ5_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x07) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ5_KWH));
    float cumulative_energy_TZ6_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x08) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ6_KWH));
    float cumulative_energy_TZ7_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x09) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ7_KWH));
    float cumulative_energy_TZ8_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x0A) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ8_KWH));

    float cumulative_energy_import_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x0B) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_IMPORT_KVAH));
    float cumulative_energy_TZ1_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x0C) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ1_KVAH));
    float cumulative_energy_TZ2_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x0D) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ2_KVAH));
    float cumulative_energy_TZ3_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x0E) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ3_KVAH));
    float cumulative_energy_TZ4_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x0F) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ4_KVAH));
    float cumulative_energy_TZ5_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x10) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ5_KVAH));
    float cumulative_energy_TZ6_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x11) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ6_KVAH));
    float cumulative_energy_TZ7_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x12) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ7_KVAH));
    float cumulative_energy_TZ8_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x13) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_TZ8_KVAH));

    float MD_kW = DlmsValueExtractor::get_numeric_or_default(rec, 0x14) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_MD_KW));

    auto md_kw_date_and_time = DlmsValueExtractor::get_octet_string(rec, 0x15);
    std::string MD_kW_date_and_time = parse_dlms_date_time(md_kw_date_and_time.data(), md_kw_date_and_time.size());

    float MD_kVA = DlmsValueExtractor::get_numeric_or_default(rec, 0x16) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_MD_KVA));

    auto md_kva_date_and_time = DlmsValueExtractor::get_octet_string(rec, 0x17);
    std::string MD_kVA_date_and_time = parse_dlms_date_time(md_kva_date_and_time.data(), md_kva_date_and_time.size());

    float billing_power_on_duration = DlmsValueExtractor::get_numeric_or_default(rec, 0x18) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_BILLING_POWER_ON_DURATION));
    float cumulative_energy_export_kWh = DlmsValueExtractor::get_numeric_or_default(rec, 0x19) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_EXPORT_KWH));
    float cumulative_energy_export_kVAh = DlmsValueExtractor::get_numeric_or_default(rec, 0x1A) * convertScalar(getScalarValue(meter_serial_no, "0200", BHP_CUMULATIVE_ENERGY_EXPORT_KVAH));

    snprintf(query_buf, sizeof(query_buf),
             "INSERT INTO dlms_history_data(meter_mac_address,meter_serial_number,gateway_id,billing_date_import_mode,average_pwr_factor_for_billing_period,cum_energy_kwh_import,cum_energy_kwh_tz1,cum_energy_kwh_tz2,cum_energy_kwh_tz3,cum_energy_kwh_tz4,cum_energy_kwh_tz5,cum_energy_kwh_tz6,cum_energy_kwh_tz7,cum_energy_kwh_tz8,cum_energy_kvah_import,cum_energy_kvah_tz1,cum_energy_kvah_tz2,cum_energy_kvah_tz3,cum_energy_kvah_tz4,cum_energy_kvah_tz5,cum_energy_kvah_tz6,cum_energy_kvah_tz7,cum_energy_kvah_tz8,max_demand_kw,max_demand_kva,md_kw_datetime,md_kva_datetime,cum_active_energy_kwh_export,cum_apparent_energy_kvah_export,billing_power_on_duration,last_download_time,cycle_id,push_alaram,error_code) VALUES('%s','%s','%s','%s',%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,'%s','%s',%.2f,%.2f,%.2f,'%s',%d, %d, %d)",

             /* Identification */
             mac_hex,
             &mac_hex[8],
             gateway_id,
             billing_date_import_mode.c_str(),

             /* kWh import */
             average_pwr_factor,
             cumulative_energy_import_kWh,
             cumulative_energy_TZ1_kWh,
             cumulative_energy_TZ2_kWh,
             cumulative_energy_TZ3_kWh,
             cumulative_energy_TZ4_kWh,
             cumulative_energy_TZ5_kWh,
             cumulative_energy_TZ6_kWh,
             cumulative_energy_TZ7_kWh,
             cumulative_energy_TZ8_kWh,

             /* kVAh import */
             cumulative_energy_import_kVAh,
             cumulative_energy_TZ1_kVAh,
             cumulative_energy_TZ2_kVAh,
             cumulative_energy_TZ3_kVAh,
             cumulative_energy_TZ4_kVAh,
             cumulative_energy_TZ5_kVAh,
             cumulative_energy_TZ6_kVAh,
             cumulative_energy_TZ7_kVAh,
             cumulative_energy_TZ8_kVAh,

             /* MD */
             MD_kW,
             MD_kVA,
             MD_kW_date_and_time.c_str(),
             MD_kVA_date_and_time.c_str(),

             /* Export + misc */
             cumulative_energy_export_kWh,
             cumulative_energy_export_kVAh,
             billing_power_on_duration,
             this->now().c_str(),
             0,
             push_status ? 1 : 0,
             push_status ? 1 : 0);

    return execute_query(query_buf);
}

// std::string MySqlDatabase::get_event_code_string_from_event_code(uint16_t event_code)
// {
//     this->print_and_log("%s start\n", __FUNCTION__);

//     char query_buf[512] = {0};

//     snprintf(query_buf, sizeof(query_buf), "SELECT event_string FROM dlms_event_codes WHERE event_code = %u", event_code);

//     if (this->execute_query(query_buf))
//         return "";

//     MYSQL_RES *res = mysql_store_result(this->mysql);
//     if (!res)
//         return "";

//     std::string event_string;

//     MYSQL_ROW row = mysql_fetch_row(res);
//     if (row && row[0])
//     {
//         event_string = row[0];
//     }

//     mysql_free_result(res);
//     return event_string;
// }

int MySqlDatabase::insert_update_hes_nms_sync_time(const char *gateway_mac, int status)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buffer[4096] = {0};

    snprintf(query_buffer, sizeof(query_buffer), "select gateway_aquired_by_nms FROM hes_nms_sync_time where gateway_id='%s' ", gateway_mac);

    if (this->execute_query(query_buffer))
    {
        return FAILURE;
    }

    MYSQL_RES *result = mysql_store_result(this->mysql);
    if (!result)
    {
        this->print_and_log("MySQL store result failed\n");
        return FAILURE;
    }

    int num_row = mysql_num_rows(result);

    if (num_row == 1)
    {
        MYSQL_ROW row = mysql_fetch_row(result);

        if (!row || !row[0])
        {
            mysql_free_result(result);
            this->print_and_log("Invalid row data\n");
            return FAILURE;
        }

        int nms_status = atoi(row[0]);
        this->print_and_log("NMS status: %d\n", nms_status);

        if (status == 1)
        {
            this->print_and_log("HES trying to acquire the network\n");
        }
        else
        {
            this->print_and_log("HES releasing the network\n");
        }

        if ((status != 0) && (nms_status == 1))
        {
            this->print_and_log("NMS acquired this gateway\n");
            mysql_free_result(result);
            return FAILURE;
        }

        snprintf(query_buffer, sizeof(query_buffer), "update hes_nms_sync_time set hes_last_rf_network_aquired_time='%s', gateway_aquired_by_hes='%d' where gateway_id='%s' ", this->now().c_str(), status, gateway_mac);
    }
    else
    {
        snprintf(query_buffer, sizeof(query_buffer), "insert into hes_nms_sync_time(gateway_id, gateway_aquired_by_hes, hes_last_rf_network_aquired_time) values('%s','%d','%s')", gateway_mac, status, this->now().c_str());
    }
    if (result != nullptr)
        mysql_free_result(result);
    return this->execute_query(query_buffer);
}

std::string MySqlDatabase::fetch_event_string(uint16_t event_code)
{
    char query[256];
    snprintf(query, sizeof(query),
             "SELECT event_string FROM dlms_event_codes WHERE event_code = %u", event_code);

    MYSQL_RES *res = nullptr;
    MYSQL_ROW row;

    if (this->execute_query(query) != 0)
    {
        print_and_log("fetch_event_string: query failed for code %u\n", event_code);
        return "";
    }

    res = mysql_store_result(this->mysql);
    if (res == nullptr)
    {
        print_and_log("fetch_event_string: no result for code %u\n", event_code);
        return "";
    }

    std::string event_string;
    if ((row = mysql_fetch_row(res)) != nullptr && row[0] != nullptr)
    {
        event_string = row[0];
    }

    mysql_free_result(res);
    return event_string;
}

int MySqlDatabase::insert_power_on_event_to_db(std::array<uint8_t, 8> node_mac_address, const char *gateway_id, PacketBuffer<DlmsRecordMap> &power_on_event, uint8_t no_of_records, uint8_t event_type)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buf[4096] = {0};

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    const DlmsRecordMap &rec = power_on_event.profile_data;
    uint16_t event_string_code = 0;

    if (no_of_records != 5)
    {
        auto rtc_raw = DlmsValueExtractor::get_numeric_or_default(rec, 0x02);
        rtc_raw += 0x386CF628; // Adjusting for epoch difference between meter and actual time (5 hours 30 minutes)
        std::string real_time_clock = format_timestamp(static_cast<uint32_t>(rtc_raw));

        auto device_id = DlmsValueExtractor::get_octet_string(rec, 0x00);
        std::string device_id_str(device_id.begin(), device_id.end());

        auto event_status_word = DlmsValueExtractor::get_octet_string(rec, 0x01);
        std::string event_status_word_str(event_status_word.begin(), event_status_word.end());

        // ============================================
        // NEW: EXTRACT ESW (Event Status Word) (index 4 / 0x04)
        // ============================================
        auto esw_raw = DlmsValueExtractor::get_octet_string(rec, 0x03);
        std::string esw_str(esw_raw.begin(), esw_raw.end());
        uint8_t event_code = 0;

        // Check if the string has at least 14 characters (index 0-13)
        if (esw_str.length() > 13)
        {
            // Direct byte access (if esw_str contains binary data)
            event_code = static_cast<uint8_t>(esw_str[13]);
        }
        else
        {
            this->print_and_log("WARNING: esw_str length (%zu) < 14, cannot extract event code at index 13\n",
                                esw_str.length());
            event_code = 0; // Default value
        }
        // Log the extracted values for debugging
        // this->print_and_log("OBIS Code: %s\n", event_status_word_str.c_str());
        // this->print_and_log("ESW String: %s\n", esw_str.c_str());
        this->print_and_log("Event Code: %u\n", event_code);

        switch (event_type)
        {
            case FI_INSTANT_POWERON_OBJECT_READ: {
                event_string_code = 102;
                std::string event_code_string = fetch_event_string(event_string_code);
                this->print_and_log("Power On Event\n");
                snprintf(query_buf, sizeof(query_buf), "INSERT INTO Push_latest_event_alarm (gateway_id, Power_event_code, Device_id, RF_mac_address, RTC, Power_event_string,  Uploaded_time) VALUES ('%s',  %u, '%s', '%s', '%s', '%s', '%s')", gateway_id, 102, device_id_str.c_str(), mac_hex, real_time_clock.c_str(), event_code_string.c_str(), this->now().c_str());
                break;
            }
            case FI_INSTANT_POWERFAIL_OBJECT_READ: {
                event_string_code = 101;
                std::string event_code_string = fetch_event_string(event_string_code);
                this->print_and_log("Power Off Event\n");
                snprintf(query_buf, sizeof(query_buf), "INSERT INTO Push_latest_event_alarm (gateway_id, Power_event_code, Device_id, RF_mac_address, RTC, Power_event_string,  Uploaded_time) VALUES ('%s', %u, '%s', '%s', '%s', '%s', '%s')", gateway_id, 101, device_id_str.c_str(), mac_hex, this->now().c_str(), event_code_string.c_str(), this->now().c_str());
                break;
            }
            case FI_INSTANT_EVENT_OBJECT_READ: {
                if (event_code == 0x02)
                {
                    event_string_code = 302;
                    std::string event_code_string = fetch_event_string(event_string_code);
                    this->print_and_log("LOAD Connect Event\n");
                    snprintf(query_buf, sizeof(query_buf), "INSERT INTO Push_latest_event_alarm (gateway_id, Control_event_code, Device_id, RF_mac_address, RTC, Control_event_string,  Uploaded_time) VALUES ('%s', %u, '%s', '%s', '%s', '%s', '%s')", gateway_id, 302, device_id_str.c_str(), mac_hex, real_time_clock.c_str(), event_code_string.c_str(), this->now().c_str());
                    ;
                }
                else if (event_code == 0x0A)
                {
                    event_string_code = 301;
                    std::string event_code_string = fetch_event_string(event_string_code);
                    this->print_and_log("LOAD Disconnect Event\n");
                    snprintf(query_buf, sizeof(query_buf), "INSERT INTO Push_latest_event_alarm (gateway_id, Control_event_code, Device_id, RF_mac_address, RTC, Control_event_string,  Uploaded_time) VALUES ('%s', %u, '%s', '%s', '%s', '%s', '%s')", gateway_id, 301, device_id_str.c_str(), mac_hex, real_time_clock.c_str(), event_code_string.c_str(), this->now().c_str());
                    ;
                }
                break;
            }

            default: {
                this->print_and_log("Defualt state\n");
                break;
            }
        }
        if (execute_query(query_buf) != 0)
        {
            this->print_and_log("push_on_off_events insert failed\n");
            return FAILURE;
        }

        return SUCCESS;
    }
    else
    {
        auto rtc_raw = DlmsValueExtractor::get_octet_string(rec, 0x00);

        std::string real_time_clock = parse_dlms_date_time_with_sec(rtc_raw.data(), rtc_raw.size());
        this->print_and_log("Parsed RTC: %s\n", real_time_clock.c_str());

        auto device_id = DlmsValueExtractor::get_octet_string(rec, 0x01);
        std::string device_id_str(device_id.begin(), device_id.end());

        auto event_status_word = DlmsValueExtractor::get_octet_string(rec, 0x02);
        std::string event_status_word_str(event_status_word.begin(), event_status_word.end());

        // ============================================
        // NEW: EXTRACT ESW (Event Status Word) (index 4 / 0x04)
        // ============================================
        auto esw_raw = DlmsValueExtractor::get_octet_string(rec, 0x04);
        std::string esw_str(esw_raw.begin(), esw_raw.end());
        uint8_t event_code = 0;

        // Check if the string has at least 14 characters (index 0-13)
        if (esw_str.length() > 13)
        {
            // Direct byte access (if esw_str contains binary data)
            event_code = static_cast<uint8_t>(esw_str[13]);
        }
        else
        {
            this->print_and_log("WARNING: esw_str length (%zu) < 14, cannot extract event code at index 13\n",
                                esw_str.length());
            event_code = 0; // Default value
        }
        // Log the extracted values for debugging
        this->print_and_log("OBIS Code: %s\n", event_status_word_str.c_str());
        this->print_and_log("ESW String: %s\n", esw_str.c_str());
        this->print_and_log("Event Code: %u\n", event_code);

        switch (event_type)
        {
            case FI_INSTANT_POWERON_OBJECT_READ: {
                event_string_code = 102;
                std::string event_code_string = fetch_event_string(event_string_code);
                this->print_and_log("Power On Event\n");
                snprintf(query_buf, sizeof(query_buf), "INSERT INTO Push_latest_event_alarm (gateway_id, Power_event_code, Device_id, RF_mac_address, RTC, Power_event_string,  Uploaded_time) VALUES ('%s', %u, '%s', '%s', '%s', '%s', '%s')", gateway_id, 102, device_id_str.c_str(), mac_hex, real_time_clock.c_str(), event_code_string.c_str(), this->now().c_str());
                break;
            }
            case FI_INSTANT_POWERFAIL_OBJECT_READ: {
                event_string_code = 101;
                std::string event_code_string = fetch_event_string(event_string_code);
                this->print_and_log("Power Off Event\n");
                snprintf(query_buf, sizeof(query_buf), "INSERT INTO Push_latest_event_alarm (gateway_id, Power_event_code, Device_id, RF_mac_address, RTC, Power_event_string,  Uploaded_time) VALUES ('%s', %u, '%s', '%s', '%s', '%s', '%s')", gateway_id, 101, device_id_str.c_str(), mac_hex, this->now().c_str(), event_code_string.c_str(), this->now().c_str());
                break;
            }
            case FI_INSTANT_EVENT_OBJECT_READ: {
                if (event_code == 0x02)
                {
                    event_string_code = 302;
                    std::string event_code_string = fetch_event_string(event_string_code);
                    this->print_and_log("LOAD Connect Event\n");
                    snprintf(query_buf, sizeof(query_buf), "INSERT INTO Push_latest_event_alarm (gateway_id, Control_event_code, Device_id, RF_mac_address, RTC, Control_event_string,  Uploaded_time) VALUES ('%s', %u, '%s', '%s', '%s', '%s', '%s')", gateway_id, 302, device_id_str.c_str(), mac_hex, real_time_clock.c_str(), event_code_string.c_str(), this->now().c_str());
                    ;
                }
                else if (event_code == 0x0A)
                {
                    event_string_code = 301;
                    std::string event_code_string = fetch_event_string(event_string_code);
                    this->print_and_log("LOAD Disconnect Event\n");
                    snprintf(query_buf, sizeof(query_buf), "INSERT INTO Push_latest_event_alarm (gateway_id, Control_event_code, Device_id, RF_mac_address, RTC, Control_event_string,  Uploaded_time) VALUES ('%s', %u, '%s', '%s', '%s', '%s', '%s')", gateway_id, 301, device_id_str.c_str(), mac_hex, real_time_clock.c_str(), event_code_string.c_str(), this->now().c_str());
                    ;
                }
                break;
            }

            default: {
                this->print_and_log("Defualt state\n");
                break;
            }
        }
        if (execute_query(query_buf) != 0)
        {
            this->print_and_log("push_on_off_events insert failed\n");
            return FAILURE;
        }
        return SUCCESS;
    }
}

int MySqlDatabase::insert_power_off_event_to_db(std::array<uint8_t, 8> node_mac_address, const char *gateway_id, PacketBuffer<DlmsRecordMap> &power_off_event)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buf[4096] = {0};

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    const DlmsRecordMap &rec = power_off_event.profile_data;

    uint8_t power_event = 101; // As per DLMS spec for power off event

    auto meter_sl_number = DlmsValueExtractor::get_octet_string(rec, 0x00);
    std::string meter_sl_number_str(meter_sl_number.begin(), meter_sl_number.end());

    auto device_id = DlmsValueExtractor::get_octet_string(rec, 0x01);
    std::string device_id_str(device_id.begin(), device_id.end());

    // uint16_t power_event = DlmsValueExtractor::get_numeric_or_default(rec, 0x02);

    snprintf(query_buf, sizeof(query_buf), "INSERT INTO push_on_off_events (gateway_id, Push_type, Event_code, Device_id, RF_mac_address, RTC, Uploaded_time) VALUES ('%s', %u, %u, '%s', '%s', '%s', '%s');", gateway_id, 1, power_event, device_id_str.c_str(), mac_hex, "-", this->now().c_str());

#if 0

    if (execute_query(query_buf) != 0)
    {
        this->print_and_log("push_on_off_events insert failed\n");
        return FAILURE;
    }

    memset(query_buf, 0, sizeof(query_buf));

    snprintf(query_buf, sizeof(query_buf), "INSERT INTO Push_latest_event_alarm (gateway_id, Device_id, RF_mac_address, Voltage_event_code, Voltage_event_string, Current_event_code, Current_event_string, Power_event_code, Power_event_string, Transaction_event_code, Transaction_event_string, Other_event_code, Other_event_string, Non_roll_over_event_code, Non_roll_over_event_string, Control_event_code, Control_event_string, RTC, Uploaded_time) VALUES ('%s','%s','%s',%u,'%s',%u,'%s',%u,'%s',%u,'%s',%u,'%s',%u,'%s',%u,'%s','%s','%s')", gateway_id, device_id_str.c_str(), mac_hex, voltage_event, voltage_event_string.c_str(), current_event, current_event_string.c_str(), power_event, power_event_string.c_str(), transaction_event, transaction_event_string.c_str(), other_event, other_event_string.c_str(), non_roll_over_event, non_roll_over_event_string.c_str(), control_event, control_event_string.c_str(), real_time_clock.c_str(), this->now().c_str());

#endif

    return execute_query(query_buf);
}

int MySqlDatabase::update_internal_firmware_version_in_meter_details(
    std::array<uint8_t, 8> node_mac_address,
    const char *gateway_id,
    uint8_t *internal_firmware_version)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    // ---- First UPDATE: meter_details ----
    char query_buf[4096] = {0};
    snprintf(query_buf, sizeof(query_buf),
             "UPDATE meter_details SET rf_module_internal_fw_version = '%s' "
             "WHERE meter_mac_address = '%s' AND gateway_id = '%s';",
             internal_firmware_version, mac_hex, gateway_id);

    int ret1 = execute_query(query_buf);
    if (ret1 != 0)
    {
        this->print_and_log("Failed to update meter_details for MAC %s (error %d)\n",
                            mac_hex, ret1);
        // return ret1;
    }
    this->print_and_log("Updated meter_details: set rf_module_internal_fw_version = '%s' for MAC %s\n",
                        internal_firmware_version, mac_hex);

    // ---- Second UPDATE: directly attempt to clear the FUOTA error ----
    // This single query checks for error_code='5' AND upload_status='21' and updates if found.
    char query_buf2[512] = {0};
    snprintf(query_buf2, sizeof(query_buf2),
             "UPDATE dlms_fuota_upload SET error_code = '2' "
             "WHERE meter_mac_address = '%s' AND error_code = '5' AND upload_status = '21';",
             mac_hex);

    int ret2 = execute_query(query_buf2);
    if (ret2 != 0)
    {
        this->print_and_log("Failed to update error_code in dlms_fuota_upload for MAC %s (error %d)\n",
                            mac_hex, 2);
        // Optional: return ret2 here if you want this failure to be critical.
        // For now, we log but keep going (original behavior).
    }
    else
    {

        this->print_and_log("No FUOTA record with error_code=5 and upload_status=21 found for MAC %s – nothing to update\n",
                            mac_hex);
    }

    // Return success (the first update succeeded)
    return 0;
}

int MySqlDatabase::update_meter_firmware_version_in_meter_details(std::array<uint8_t, 8> node_mac_address, const char *gateway_id, uint8_t *meter_firmware_version)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buf[4096] = {0};

    char mac_hex[17] = {0};
    PullData::mac_to_hex(node_mac_address, mac_hex);

    snprintf(query_buf, sizeof(query_buf), "UPDATE meter_details SET meter_firmware_version = '%s' WHERE meter_mac_address = '%s' AND gateway_id = '%s';", meter_firmware_version, mac_hex, gateway_id);

    char query_buf2[512] = {0};
    snprintf(query_buf2, sizeof(query_buf2),
             "UPDATE dlms_meter_fuota_upload SET error_code = '2' WHERE meter_mac_address = '%s' AND error_code = '5' and upload_status = '21';",
             mac_hex);

    int ret2 = execute_query(query_buf2);
    if (ret2 != 0)
    {
        this->print_and_log("Failed to update error_code in dlms_fuota_upload for MAC %s (error %d)\n", mac_hex, 2);
    }
    else
        this->print_and_log("Updated error_code (set to '2') for MAC %s in dlms_fuota_upload \n", mac_hex);

    return execute_query(query_buf);
}

bool MySqlDatabase::update_dlms_mqtt_info(char *gateway_id, uint8_t status)
{
    char query_buffer[1024] = {0};
    char query_check_buffer[1024] = {0};
    std::string time_str;

    Client::client_get_time(time_str, 2);

    // ─── STATUS 0 : mark disconnected ────────────────────────────────────────
    if (status == 0)
    {
        snprintf(query_buffer, sizeof(query_buffer),
                 "UPDATE dlms_mqtt_info SET last_disconnected_time = '%s' , "
                 "mqtt_sub_status = 0 WHERE gateway_id = '%s';",
                 time_str.c_str(), gateway_id);

        if (this->execute_query(query_buffer) == FAILURE)
        {
            this->print_and_log("❌ Failed to execute UPDATE (disconnect) query.\n");
            return FAILURE;
        }
        return SUCCESS;
    }

    // ─── STATUS 1 : mark connected (reset ODM/FUOTA flags + upsert mqtt info) ─
    else if (status == 1)
    {
        // 1. Reset ODM & FUOTA flags
        // snprintf(query_check_buffer, sizeof(query_check_buffer),
        //          "UPDATE odm_fuota_status_flag SET odm_status_flag = 0, "
        //          "fuota_status_flag = 0, last_update_time = '%s' "
        //          "WHERE gateway_id = '%s';",
        //          time_str.c_str(), gateway_id);

        // if (this->execute_query(query_check_buffer) == FAILURE)
        // {
        //     this->print_and_log("❌ Failed to reset odm_fuota_status_flag.\n");
        //     return FAILURE;
        // }

        // 2. Check whether this gateway already has a row in dlms_mqtt_info
        snprintf(query_buffer, sizeof(query_buffer),
                 "SELECT 1 FROM dlms_mqtt_info WHERE gateway_id = '%s' LIMIT 1;",
                 gateway_id);

        if (this->execute_query(query_buffer) == FAILURE)
        {
            this->print_and_log("❌ Gateway existence check query failed.\n");
            return FAILURE;
        }

        bool gateway_exists = false;

        {
            std::lock_guard<std::mutex> lock(this->mysql_mutex);
            MYSQL_RES *result = mysql_store_result(this->mysql);

            // mysql_store_result can return nullptr even on success (non-SELECT).
            // Guard it to avoid SIGABRT on nullptr dereference.
            if (result == nullptr)
            {
                this->print_and_log("❌ mysql_store_result returned NULL.\n");
                return FAILURE;
            }

            gateway_exists = (mysql_num_rows(result) > 0);

            // Free result immediately — we only needed the row count.
            mysql_free_result(result);
            result = nullptr;
        }

        // 3. UPDATE if row exists, INSERT otherwise
        memset(query_buffer, 0, sizeof(query_buffer));

        if (gateway_exists)
        {
            snprintf(query_buffer, sizeof(query_buffer),
                     "UPDATE dlms_mqtt_info SET last_connected_time = '%s' , "
                     "mqtt_sub_status = 1 WHERE gateway_id = '%s';",
                     time_str.c_str(), gateway_id);

            if (this->execute_query(query_buffer) == FAILURE)
            {
                this->print_and_log("❌ Failed to execute UPDATE (connect) query.\n");
                return FAILURE;
            }
        }
        else
        {
            snprintf(query_buffer, sizeof(query_buffer),
                     "INSERT INTO dlms_mqtt_info "
                     "(gateway_id, last_connected_time, mqtt_sub_status) "
                     "VALUES ('%s', '%s', 1);",
                     gateway_id, time_str.c_str());

            if (this->execute_query(query_buffer) == FAILURE)
            {
                this->print_and_log("❌ Failed to execute INSERT query.\n");
                return FAILURE;
            }
        }

        return SUCCESS;
    }

    // ─── Unknown status ───────────────────────────────────────────────────────
    this->print_and_log("❌ update_dlms_mqtt_info: unknown status value.\n");
    return FAILURE;
}

void MySqlDatabase::load_scaler_details_from_db(const std::string &meter_serial_no, char *gateway_id, Client *Client)
{
    std::string meter_manufacture_name;
    std::string FW_version;
    std::string attribute_id;
    //  Check if meter serial exists
    auto meter_it = Client->meter_info_map.find(meter_serial_no);
    if (meter_it != Client->meter_info_map.end())
    {
        return; // Meter serial found, no need to load
    }

    char query_buffer[512];

    // ✅ STEP 1: Fetch manufacturer name for this meter serial number
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT meter_manufacture_name,meter_firmware_version "
             "FROM meter_details "
             "WHERE gateway_id='%s' AND meter_address='%s';",
             gateway_id, meter_serial_no.c_str());

    int qres = this->execute_query(query_buffer);
    if (qres == FAILURE)
        return;

    MYSQL_RES *result;
    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        result = mysql_store_result(this->mysql);
    }
    if (!result)
        return;

    MYSQL_ROW row = mysql_fetch_row(result);
    if (!row)
    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        mysql_free_result(result);
        this->print_and_log("[DB] No manufacturer found for meter serial: %s\n", meter_serial_no.c_str());
        return;
    }

    meter_manufacture_name = std::string(row[0] ? row[0] : "");
    FW_version = std::string(row[1] ? row[1] : "");

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        mysql_free_result(result);
    }

    this->print_and_log("[DB] Found manufacturer '%s' for meter serial: %s\n",
                        meter_manufacture_name.c_str(), meter_serial_no.c_str());

    // ✅ STEP 3: Fetch ALL scalar values for this manufacturer/profile
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT meter_supported_index, scalar_value,attribute_id "
             "FROM meter_supported_attributes "
             "WHERE manufacturer_name='%s' and firmware_version = '%s'"
             "ORDER BY meter_supported_index;",
             meter_manufacture_name.c_str(), FW_version.c_str());

    int qres2 = this->execute_query(query_buffer);
    if (qres2 == FAILURE)
        return;

    MYSQL_RES *scalar_result;
    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        scalar_result = mysql_store_result(this->mysql);
    }
    if (!scalar_result)
        return;

    // ✅ STEP 4: Parse results → store in manufacture_details
    MYSQL_ROW scalar_row;
    while ((scalar_row = mysql_fetch_row(scalar_result)) != NULL)
    {
        uint8_t index_byte = static_cast<uint8_t>(atoi(scalar_row[0])); // meter_supported_index
        int32_t scalar_val = static_cast<int32_t>(atoi(scalar_row[1])); // scalar_value
        attribute_id = std::string(scalar_row[2] ? scalar_row[2] : ""); // attribute_id

        // Store in map: {"0100", index_byte} → scalar_val
        Client->manufacture_details[{attribute_id.c_str(), index_byte}] = scalar_val;
    }
    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        mysql_free_result(scalar_result);
    }

    // ✅ STEP 5: Call addManufacturer with loaded data
    if (!Client->manufacture_details.empty())
    {
        Client->addManufacturer(meter_manufacture_name, Client->manufacture_details);
        Client->manufacture_details.clear(); // Clear temporary storage after adding to Client
    }
    else
    {
        this->print_and_log("[DB] No scalar data found for %s\n",
                            meter_manufacture_name.c_str());
        return;
    }
    get_meter_details_from_db(meter_manufacture_name, FW_version, gateway_id);
}

int MySqlDatabase::check_for_scaler_before_insert(const char *meter_manufacture_name, const char *meter_fw_version, int profile_name)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char query_buffer[512] = {0};

    MYSQL_RES *result = nullptr;

    char attribute_id_hex[5] = {0}; // "0100\0"

    snprintf(attribute_id_hex, sizeof(attribute_id_hex), "%02X00", profile_name);

    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT COUNT(*) FROM meter_supported_attributes WHERE manufacturer_name='%s' and firmware_version='%s' and attribute_id = %s;",
             meter_manufacture_name, meter_fw_version, attribute_id_hex);

    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("Query executed Failed.\n");
        return FAILURE;
    }

    result = mysql_store_result(this->mysql);
    if (result && mysql_num_rows(result) > 0)
    {
        MYSQL_ROW row = mysql_fetch_row(result);
        int row_count = atoi(row[0]);
        mysql_free_result(result);

        if (row_count > 0)
        {
            this->print_and_log("✅ [%s] [%s] [%s] Scaler already exists in DB\n", meter_manufacture_name, meter_fw_version, attribute_id_hex);
            return SUCCESS;
        }
        else
        {
            return FAILURE;
        }
    }
    return FAILURE;
}

float MySqlDatabase::convertScalar(int32_t raw)
{
    return std::pow(10.0f, raw); // -1 → 0.1, -2 → 0.01, 0-> 1.0 ,1 → 10, 2 → 100, 3 → 1000, etc.
}

int32_t MySqlDatabase::getScalarValue(const std::string &meter_serial_no, const std::string &attribute_id, uint8_t index)
{
    auto meter_it = this->meter_info_map.find(meter_serial_no);
    if (meter_it != this->meter_info_map.end())
    {
        this->print_and_log("[STAGE1]\n");
        MeterInfo info = meter_it->second;
        std::string manufacturer = info.manufacturer;
        this->print_and_log("[MANUFACTURER] = %s\n", manufacturer.c_str());
        auto manufacturer_it = this->manufacturer_scalar_map.find(manufacturer);
        if (manufacturer_it != this->manufacturer_scalar_map.end())
        {
            this->print_and_log("[STAGE2]\n");

            auto attr_it = manufacturer_it->second.scalar_values.find({attribute_id, index});
            if (attr_it != manufacturer_it->second.scalar_values.end())
            {
                this->print_and_log("[SCALAR VALUE] = %d\n", attr_it->second);
                return attr_it->second;
            }
        }
    }

    this->print_and_log("[N0 value]\n");
    return 0; // Default value
}

/*.................................Added BY LHK on 20112025......
 *........FUOTA Dependent Functions..............................*/

// Get the alternate path at timeout try then back to primary path

int MySqlDatabase::getalternate_source_route_network_from_db(char *query_buffer, unsigned char *dcuid, unsigned char *target_mac, Fuota *pan_list_ptr)
{
    if (!dcuid || !target_mac || !pan_list_ptr || !query_buffer)
        return FAILURE;

    this->print_and_log("Func: %s\n", __FUNCTION__);

    // Build query
    // snprintf(query_buffer, 1024, "SELECT target_mac_address, hop_count, path FROM alternate_source_route_network WHERE gateway_id = '%s' and target_mac_address = '%s' ORDER BY hop_count ASC LIMIT 2;", dcuid, target_mac);

    snprintf(query_buffer, 1024, "SELECT target_mac_address, hop_count, path FROM alternate_source_route_network WHERE gateway_id = '%s' and target_mac_address = '%s' ORDER BY hop_count ASC;", dcuid, target_mac);

    this->print_and_log("query_buffer: %s\n", query_buffer);

    // Ensure DB connection is alive before executing query
    if (!check_and_reconnect())
        return FAILURE;

    // Execute SELECT
    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        if (mysql_query(this->mysql, query_buffer) != 0)
        {
            this->print_and_log("MySQL Query Error: %s\n", mysql_error(this->mysql));
            return FAILURE;
        }
    }

    MYSQL_RES *result = mysql_store_result(this->mysql);
    if (!result)
    {
        this->print_and_log("mysql_store_result failed: %s\n", mysql_error(this->mysql));
        return FAILURE;
    }

    int num_row = mysql_num_rows(result);
    this->print_and_log("Rows fetched: %d\n", num_row);

    pan_list_ptr->alternatepaths.reset();

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result)) != nullptr)
    {
        if (!row[0] || !row[1] || !row[2])
            continue;

        int hop_count = atoi(row[1]);
        if (hop_count <= 0 || hop_count > 64)
            continue;

        size_t expected_hex_len = (size_t)hop_count * 16;
        if (strlen(row[2]) < expected_hex_len)
            continue;

        uint8_t node_mac_address[8]{};
        uint8_t path_data[512]{};

        Utility::aschexstr2hex(node_mac_address, row[0], 8);
        Utility::aschexstr2hex(path_data, row[2], hop_count * 8);

        pan_list_ptr->insert_alternate_path(node_mac_address, path_data, (unsigned char)hop_count, (size_t)hop_count * 8);
    }

    mysql_free_result(result);

    if (num_row > 0)
    {
        pan_list_ptr->print_alternate_paths();
        return e_success_0;
    }

    return FAILURE;
}

/*
 * To get the rf meter previous firmware version
 */
int MySqlDatabase::get_rf_internal_firmware_version_from_meter_details(char *query_buffer, unsigned char *dcuid, unsigned char *meter_mac_address, char *fw_version_out)
{
    if (!dcuid || !fw_version_out || !query_buffer || !meter_mac_address)
        return FAILURE;

    this->print_and_log("%s invoked\n", __FUNCTION__);

    fw_version_out[0] = '\0';

    char mac_str[17]{0};
    sprintf(mac_str, "3CC1F601%02X%02X%02X%02X", meter_mac_address[4], meter_mac_address[5], meter_mac_address[6], meter_mac_address[7]);

    snprintf(query_buffer, 512, "SELECT rf_module_internal_fw_version  FROM meter_details  WHERE meter_mac_address='%s' AND gateway_id='%s'  LIMIT 1;", mac_str, dcuid);

    this->print_and_log("Executing query: %s\n", query_buffer);

    if (!check_and_reconnect())
        return FAILURE;

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        if (mysql_query(this->mysql, query_buffer) != 0)
        {
            this->print_and_log("MySQL Error: %s\n", mysql_error(this->mysql));
            return FAILURE;
        }
    }

    MYSQL_RES *result = mysql_store_result(this->mysql);
    if (!result)
    {
        this->print_and_log("mysql_store_result error: %s\n", mysql_error(this->mysql));
        return FAILURE;
    }

    if (mysql_num_rows(result) > 0)
    {
        MYSQL_ROW row = mysql_fetch_row(result);
        if (row && row[0])
        {
            strncpy(fw_version_out, row[0], 127);
            fw_version_out[127] = '\0';
            this->print_and_log("Firmware version found: %s\n", fw_version_out);
        }
    }

    mysql_free_result(result);
    return SUCCESS;
}

int MySqlDatabase::Arrange_route_path(unsigned char *source, unsigned char *dest, short int hop_count)
{
    this->print_and_log("Arrange_route_path function invoed\n");
    size_t dest_len = (hop_count > 0) ? (size_t)hop_count * 4u : 0u;
    if (dest_len)
        memset(dest, 0, dest_len);
    unsigned char dest_data[8];
    char source_data[10];
    short int track_index = 8, track_index1 = 0;
    for (short int i = 0; i < hop_count; i++)
    {
        memset(&dest_data[0], 0, sizeof(dest_data));
        memset(&source_data[0], 0, sizeof(source_data));

        memcpy(&source_data[0], &source[track_index], 8);

        Utility::aschexstr2hex(dest_data, source_data, 4);
        memcpy(&dest[track_index1], dest_data, 4);
        track_index1 += 4;
        track_index += 16;
    }

    this->print_and_log("4 byte Route is % d\n", track_index1);
    for (short int i = 0; i < track_index1; i++)
    {
        this->print_and_log("%02X ", dest[i]);
    }
    this->print_and_log("\n");
    this->print_and_log("***************\n");

    return 0;
}

int MySqlDatabase::check_gateway_nodelist_empty_or_not(unsigned char *dcuid)
{
    this->print_and_log("Function Invoked: checkgateway_nodelist_empty_or_not\n");

    MYSQL_RES *result = nullptr;
    MYSQL_ROW row;
    char query_buffer[512];

    sprintf(query_buffer, "SELECT COUNT(*) FROM source_route_network WHERE gateway_id = '%s' AND disconnected_from_gateway = 0", dcuid);

    this->print_and_log("Executing Query : %s\n", query_buffer);

    // if (!this->connect_to_mysql())
    //     return -1;

    if (mysql_query(this->mysql, query_buffer) != 0)
    {
        this->print_and_log("MySQL Query Failed: %s\n", mysql_error(this->mysql));
        return -1;
    }

    result = mysql_store_result(this->mysql);
    if (!result)
    {
        this->print_and_log("mysql_store_result returned NULL\n");
        return -1;
    }

    row = mysql_fetch_row(result);
    if (!row || !row[0])
    {
        mysql_free_result(result);
        return -1;
    }

    int count = atoi(row[0]);
    mysql_free_result(result);

    this->print_and_log("Gateway Under Nodes count = %d\n", count);

    /*
     * Requirement:
     * rows present  -> return 0
     * no rows       -> return 1
     */
    if (count > 0)
        return 0; // nodes present
    else
        return 1; // node list empty
}

/*
 * To get the Routers list under gateway meter
 */
int MySqlDatabase::get_the_gateway_undernodes_details_for_fuota(char *query_buffer, unsigned char *dcuid, Fuota *pan_list_ptr)
{

    this->print_and_log("Function: get_the_gatewayundernodes_details_for_fuota\n");

    MYSQL_RES *result = nullptr;
    MYSQL_ROW row;
    int rc = 0;

    sprintf(query_buffer, "SELECT target_mac_address, path, hop_count FROM source_route_network WHERE gateway_id ='%s' and disconnected_from_gateway = 0", dcuid);

    this->print_and_log("Executing Query : %s\n", query_buffer);

    rc = mysql_query(this->mysql, query_buffer);
    if (rc != 0)
    {
        this->print_and_log("MySQL Query Failed: %s\n", mysql_error(this->mysql));
        return -1;
    }
    else
    {

        this->print_and_log("SQL Query Return Value = %d\n", rc);
    }

    result = mysql_store_result(this->mysql);
    if (!result)
    {
        this->print_and_log("mysql_store_result returned NULL\n");
        return FAILURE;
    }

    int no_row = mysql_num_rows(result);

    this->print_and_log("Meters found in sourceroute_network:%d\n ", no_row); // 26122025

    if (!pan_list_ptr->gate_node)
    {
        pan_list_ptr->gate_node = new gateway_details();
    }

    if (!pan_list_ptr->gate_node->meter_list)
    {
        pan_list_ptr->gate_node->meter_list = new vector<struct meter_vital_info *>();
    }
    else
    {
        // Clean up any existing entries to avoid leaks and reuse the vector
        for (auto &m : *(pan_list_ptr->gate_node->meter_list))
        {
            delete m;
        }
        pan_list_ptr->gate_node->meter_list->clear();
    }

    if (no_row > 0)
    {
        pan_list_ptr->gate_node->total_meter_under_gatway = no_row;
    }
    else
    {
        this->print_and_log("No meters found under gateway, Then it's Gateway only Fuota upload state!\n");
        pan_list_ptr->gate_node->total_meter_under_gatway = 0;
        mysql_free_result(result);
        return e_success_0;
    }
    unsigned char dest_data[10] = {0};
    char source_data[20] = {0};
    unsigned char route_data[100] = {0};

    while ((row = mysql_fetch_row(result)) != NULL)
    {
        if (!row[0] || !row[1] || !row[2])
            continue;

        size_t mac_len = strlen(row[0]);
        if (mac_len < 16)
        {
            this->print_and_log("Skipping row: MAC length %zu insufficient\n", mac_len);
            continue;
        }

        struct meter_vital_info *node_info = new meter_vital_info();
        if (!node_info)
        {
            this->print_and_log("Failed to allocate memory for node_info\n");
            continue;
        }

        memset(node_info, 0, sizeof(struct meter_vital_info));
        memcpy(source_data, row[0], 16); // MAC as ASCII

        // store first up-to-8 bytes as serial safely
        size_t copy_len = (mac_len >= 8) ? 8 : mac_len;
        memset(node_info->meter_serial_number, 0, sizeof(node_info->meter_serial_number));
        memcpy(node_info->meter_serial_number, row[0], copy_len);

        Utility::aschexstr2hex(dest_data, source_data, 8); // Convert ASCII to hex
        memcpy(node_info->meter_mac_address, dest_data, 8);

        node_info->hop_count = atoi(row[2]);

        if (node_info->hop_count > 0)
        {
            size_t expected_ascii_len = (size_t)node_info->hop_count * 16;
            size_t path_len = strlen(row[1]);
            if (path_len < expected_ascii_len)
            {
                this->print_and_log("Skipping row: path length %zu < expected %zu\n", path_len, expected_ascii_len);
                delete node_info;
                continue;
            }

            memcpy(node_info->route_path, row[1], node_info->hop_count * 16);

            this->Arrange_route_path(node_info->route_path, route_data, node_info->hop_count);

            memset(node_info->route_path, 0, sizeof(node_info->route_path));
            memcpy(node_info->route_path, route_data, node_info->hop_count * 4);
        }

        pan_list_ptr->gate_node->meter_list->push_back(node_info);
    }

    mysql_free_result(result);

    // Print result
    this->print_and_log("------- Gateway Node Route Info -------\n");

    for (auto &meter : *(pan_list_ptr->gate_node->meter_list))
    {
        this->print_and_log("Target MAC: ");
        for (int i = 0; i < 8; i++)
            this->print_and_log("%02X ", meter->meter_mac_address[i]);
        this->print_and_log("\nHop Count: %d\n", meter->hop_count);
        this->print_and_log("Route Path: ");
        for (int i = 0; i < meter->hop_count * 4; i++)
            this->print_and_log("%02X ", meter->route_path[i]);
        this->print_and_log("\n");
    }
    this->print_and_log("------- Gateway Node Route Info List End-------\n");

    return e_success_0;
}

/*
 * Update the unsilenced meters serial number , hopcount , list of nodes count and status of nodes(i.e. it's unsilence successfuly or not )
 */

int MySqlDatabase::insert_fuota_Unsilenced_meter_details_in_db(char *query_buffer, unsigned char *meter_mac, unsigned char *dcuid, int silence_status, int hopCount)
{
    this->print_and_log("Function: %s\n", __FUNCTION__);

    if (!query_buffer || !dcuid)
        return FAILURE;

    std::string meter_mac_str;

    if (meter_mac && hopCount != 0)
    {
        // meter_mac is provided — convert binary MAC to hex string (always use provided MAC)
        meter_mac_str = Utility::mac_to_string_nocolon(meter_mac);
        this->print_and_log("DB->Leaf MAC: %s (hop_count=%d)\n", meter_mac_str.c_str(), hopCount);
    }
    else
    {
        // meter_mac is null — use gateway/dcuid as the meter MAC (gateway self-silence)
        meter_mac_str = (char *)dcuid;
        this->print_and_log("DB->Gateway MAC: %s (hop_count=%d)\n", meter_mac_str.c_str(), hopCount);
    }

    // UPSERT query (NO duplicates per gateway + meter)
    sprintf(query_buffer, "INSERT INTO unsilenced_nodes_for_fuota (gateway_id, meter_mac_address, hop_count, Fuota_status, last_update_time)  VALUES ('%s', '%s', %d, %d, NOW()) ON DUPLICATE KEY UPDATE hop_count = VALUES(hop_count), Fuota_status = VALUES(Fuota_status), last_update_time = NOW();", dcuid, meter_mac_str.c_str(), hopCount, silence_status);

    // this->print_and_log("Executing Query: %s\n", query_buffer);

    return this->execute_query(query_buffer);
}

int MySqlDatabase::updatefuota_Unsilenced_meter_details_in_db(char *query_buffer, unsigned char *meter_mac, unsigned char *dcuid, int hopCount)
{
    this->print_and_log("Function: %s\n", __FUNCTION__);

    if (!query_buffer || !meter_mac || !dcuid)
        return FAILURE;

    std::string meter_mac_str;

    if (hopCount != 0 && meter_mac)
    {
        meter_mac_str = Utility::mac_to_string_nocolon(meter_mac);
        this->print_and_log("DB->Leaf MAC: %s\n", meter_mac_str.c_str());
    }
    else
    {
        // Gateway/self node
        meter_mac_str = (char *)dcuid;
    }

    this->print_and_log("FUOTA completed for meter: %s\n", meter_mac_str.c_str());

    sprintf(query_buffer, "UPDATE unsilenced_nodes_for_fuota SET Fuota_status = 0, last_update_time = NOW() WHERE gateway_id = '%s' AND meter_mac_address = '%s';", dcuid, meter_mac_str.c_str());

    // this->print_and_log("Executing Query: %s\n", query_buffer);

    return this->execute_query(query_buffer);
}

int MySqlDatabase::get_no_of_attempts_from_db(unsigned int req_id)
{
    int attempts = 0;
    char query[128];
    snprintf(query, sizeof(query), "SELECT no_of_attempts FROM dlms_fuota_upload WHERE request_id=%u",
             req_id);

    if (this->execute_query(query) == SUCCESS)
    {
        MYSQL_RES *res = mysql_store_result(this->mysql);
        if (res)
        {
            MYSQL_ROW row = mysql_fetch_row(res);
            if (row && row[0])
                attempts = atoi(row[0]);

            mysql_free_result(res);
        }
    }
    return attempts;
}

bool MySqlDatabase::get_request_command_by_id(unsigned int req_id, std::string &out_request_command)
{
    char query[256] = {0};
    snprintf(query, sizeof(query), "SELECT request_command FROM dlms_fuota_upload WHERE request_id=%u LIMIT 1", req_id);

    if (this->execute_query(query) != SUCCESS)
        return false;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row = mysql_fetch_row(res);
    if (row && row[0])
    {
        out_request_command = row[0];
        mysql_free_result(res);
        return true;
    }
    mysql_free_result(res);
    return false;
}

/*
 * during Fuota Update the  progressing statuses
 */
#if 0
int MySqlDatabase::update_ondemand_RF_Fuota_upload_status(char *query_buffer, unsigned int req_id, int status, int error_code, bool is_current_request)
{
    this->print_and_log("Function: %s\n", __FUNCTION__);
    std::string server_time;
    Client::client_get_time(server_time, 2);

    int no_of_attempts = -1;
    const int MAX_ATTEMPTS = 3;

    // 31032026 Determine no_of_attempts logic based on error_code
    if (error_code == 3 /* gateway disconnect */)
    {
        const int MAX_DISCONNECT_RETRIES = MAX_ATTEMPTS; // immediate retry budget

        if (is_current_request)
        {
            // Immediate (in-memory) disconnect retry budget — use Fuota's per-request counter
            int disconnect_count = 0;
            if (this->fuota)
            {
                disconnect_count = this->fuota->increment_disconnect_retry_count(req_id);
                this->print_and_log("the increment_disconnect_retry_count returned %d for request_id %u\n", disconnect_count, req_id);
            }

            this->print_and_log("Gateway disconnect detected for request_id %u. immediate disconnect count: %d\n", req_id, disconnect_count);
            sprintf(query_buffer, "UPDATE dlms_fuota_upload SET status = 23, error_code =3, last_update_time = '%s',no_of_attempts = no_of_attempts+1 WHERE request_id = %u", server_time.c_str(), no_of_attempts, req_id);

            if (disconnect_count < MAX_DISCONNECT_RETRIES)
            {
                // Allow immediate retry without touching DB global attempts
                this->print_and_log("Gateway disconnect for request_id %u; immediate retry allowed (%d/%d)\n", req_id, disconnect_count, MAX_DISCONNECT_RETRIES);

                no_of_attempts = -1; // do not update no_of_attempts in DB attempts
            }
            else
            {
                // Exhausted immediate retries for this execution burst
                if (this->fuota)
                    this->fuota->reset_disconnect_retry_count(req_id);

                bool is_group = false;
                if (this->fuota)
                    is_group = this->fuota->has_other_pending_requests(req_id);

                if (!is_group)
                {
                    // Single-request: mark final failure
                    this->print_and_log("Request_id %u is the only pending FUOTA request and disconnect retries are exhausted; marking final failure.\n", req_id);
                    status = FuotaProgStatus::FUOTA_FAILED;
                    error_code = 0;
                    no_of_attempts = MAX_ATTEMPTS;
                }
                else
                {
                    // Grouped requests: try to requeue and treat that as one global cycle
                    this->print_and_log("Gateway disconnect for request_id %u exhausted immediate retries; attempting to requeue for grouped retry.\n", req_id);
                    bool requeued = false;
                    if (this->fuota)
                    {
                        requeued = this->fuota->requeue_current_fuota_request_for_retry(req_id);
                        this->print_and_log("Requeue helper returned %d for request_id %u\n", requeued, req_id);
                    }

                    if (requeued)
                    {
                        int db_attempts = this->get_no_of_attempts_from_db(req_id);
                        db_attempts++;
                        this->print_and_log("Request_id %u requeued; incrementing global no_of_attempts to %d\n", req_id, db_attempts);

                        if (db_attempts >= MAX_ATTEMPTS)
                        {
                            this->print_and_log("Request_id %u exceeded global attempts -> marking final failure.\n", req_id);
                            status = FuotaProgStatus::FUOTA_FAILED;
                            error_code = 0;
                            no_of_attempts = db_attempts;
                            sprintf(query_buffer, "UPDATE dlms_fuota_upload SET upload_status = %d, error_code = %d, no_of_attempts = %d, uploaded_time = '%s' WHERE request_id = %u", status, error_code, no_of_attempts, server_time.c_str(), req_id);
                        }
                        else
                        {
                            // Update DB attempt counter but keep status as gateway disconnect so resume is preserved
                            this->print_and_log("Request_id %u requeued; preserving gateway disconnect status for later resume. no_of_attempts=%d\n", req_id, db_attempts);
                            no_of_attempts = db_attempts;
                            sprintf(query_buffer, "UPDATE dlms_fuota_upload SET upload_status = %d, error_code = %d, no_of_attempts = %d, uploaded_time = '%s' WHERE request_id = %u", status, error_code, no_of_attempts, server_time.c_str(), req_id);
                        }
                    }
                    else
                    {
                        // Could not requeue at runtime; if there are no other pending requests, fail
                        bool has_other_pending = false;
                        if (this->fuota)
                            has_other_pending = this->fuota->has_other_pending_requests(req_id);

                        if (!has_other_pending)
                        {
                            this->print_and_log("Request_id %u is the only pending FUOTA request and disconnect retries are exhausted; marking final failure.\n", req_id);
                            status = FuotaProgStatus::FUOTA_FAILED;
                            error_code = 0;
                            no_of_attempts = MAX_ATTEMPTS;
                        }
                        else
                        {
                            this->print_and_log("Request_id %u could not be requeued after exhausting disconnect retries; preserving gateway disconnect status for later resume if possible.\n", req_id);
                        }
                    }
                }
            }
        }
        else
        {
            // Non-active request (queued) — attempt to requeue it if FUOTA runtime is available.
            bool requeued = false;
            if (this->fuota)
            {
                this->print_and_log("Queued request_id %u marked as gateway disconnect. Attempting runtime requeue for non-active request\n", req_id);
                requeued = this->fuota->requeue_current_fuota_request_for_retry(req_id);
                this->print_and_log("Requeue helper returned %d for queued request_id %u\n", requeued, req_id);
            }

            if (!requeued)
            {
                this->print_and_log("Queued request_id %u could not be requeued at runtime; preserving no_of_attempts for non-active request\n", req_id);
            }
        }
    }
    else if (error_code == 1)
    {
        // In-progress updates should keep the existing attempt counter.
        char attempt_buffer[128] = {0};
        snprintf(attempt_buffer, sizeof(attempt_buffer), "SELECT no_of_attempts FROM dlms_fuota_upload WHERE request_id = %u", req_id);
        if (this->execute_query(attempt_buffer) == FAILURE)
        {
            this->print_and_log("Failed to fetch no_of_attempts for in-progress update\n");
        }
        else
        {
            MYSQL_RES *res = mysql_store_result(this->mysql);
            if (res)
            {
                MYSQL_ROW row = mysql_fetch_row(res);
                if (row && row[0])
                {
                    no_of_attempts = atoi(row[0]);
                }
                mysql_free_result(res);
            }
        }
        this->print_and_log("In-progress update for request_id %u preserving no_of_attempts=%d\n", req_id, no_of_attempts);
    }
    else if (error_code == 2)
    {
        // Progress or success: reset attempts
        no_of_attempts = 0;
    }

    if (no_of_attempts >= 0)
    {
        sprintf(query_buffer, "UPDATE dlms_fuota_upload  SET upload_status = %d, error_code = %d, no_of_attempts = %d, uploaded_time = '%s' WHERE request_id = %u", status, error_code, no_of_attempts, server_time.c_str(), req_id);
    }
    else
    {
        sprintf(query_buffer, "UPDATE dlms_fuota_upload  SET upload_status = %d, error_code = %d, uploaded_time = '%s' WHERE request_id = %u", status, error_code, server_time.c_str(), req_id);
    }

    int ret = this->execute_query(query_buffer);

    if (ret == FAILURE)
    {
        this->print_and_log("FUOTA status update failed, storing pending query\n");
    }

    this->print_and_log("ret update_ondemand fuotaupload_status = %d\n", ret);
    return ret;
}
#endif

int MySqlDatabase::update_ondemand_RF_Fuota_upload_status(
    char *query_buffer,
    unsigned int req_id,
    int status,
    int error_code,
    bool is_current_request)
{
    this->print_and_log("Function: %s\n", __FUNCTION__);

    std::string server_time;
    Client::client_get_time(server_time, 2);

    int no_of_attempts = 0;
    int queue_round_attempt = 0;

    const int MAX_IMMEDIATE_RETRIES = 3;
    const int MAX_QUEUE_ROUNDS = 3;

    // 🔹 Fetch current counters
    char select_query[256] = {0};
    snprintf(select_query, sizeof(select_query), "SELECT no_of_attempts, queue_round_attempt FROM dlms_fuota_upload WHERE request_id = %u", req_id);

    if (this->execute_query(select_query) == SUCCESS)
    {
        MYSQL_RES *res = mysql_store_result(this->mysql);
        if (res)
        {
            MYSQL_ROW row = mysql_fetch_row(res);
            if (row)
            {
                if (row[0])
                    no_of_attempts = atoi(row[0]);
                if (row[1])
                    queue_round_attempt = atoi(row[1]);
            }
            mysql_free_result(res);
        }
    }

    this->print_and_log("Req %u: attempts=%d, rounds=%d\n", req_id, no_of_attempts, queue_round_attempt);

    // ============================================================
    // 🔥 HANDLE GATEWAY DISCONNECT
    // ============================================================
    if (error_code == 3)
    {
        if (is_current_request)
        {
            // Use in-memory immediate retry counter managed by Fuota.
            int disconnect_count = 0;
            if (this->fuota)
            {
                disconnect_count = this->fuota->increment_disconnect_retry_count(req_id);
                this->print_and_log("Gateway disconnect: increment_disconnect_retry_count returned %d for request_id %u\n", disconnect_count, req_id);
            }

            if (disconnect_count < MAX_IMMEDIATE_RETRIES)
            {
                // Immediate transient retry — do NOT increment DB global attempt counters.
                this->print_and_log("Gateway Disconnect Req %u: Immediate in-memory retry %d/%d (DB counters unchanged)\n", req_id, disconnect_count, MAX_IMMEDIATE_RETRIES);
                status = FuotaProgStatus::GATEWAY_DISCONNECTED;
                error_code = 3;
            }
            else
            {
                // Exhausted immediate in-memory retries → start a queued retry round.
                if (this->fuota)
                    this->fuota->reset_disconnect_retry_count(req_id);

                queue_round_attempt++;
                no_of_attempts++; // count one global attempt for this completed immediate-retry cycle
                this->print_and_log("Gateway Disconnect Req %u: Immediate retries exhausted, starting queue round %d (global attempts=%d)\n", req_id, queue_round_attempt, no_of_attempts);

                if (queue_round_attempt >= MAX_QUEUE_ROUNDS)
                {
                    this->print_and_log("Gateway Disconnect Req %u: Final failure after max queue rounds=%d\n", req_id, MAX_QUEUE_ROUNDS);
                    status = FuotaProgStatus::RESUME_REQUEST_FAILED;
                    error_code = 0;
                    queue_round_attempt = 0;
                }
                else
                {
                    bool requeued = false;
                    if (this->fuota)
                    {
                        this->print_and_log("Gateway Disconnect Req %u: Attempting runtime requeue to tail for later retry\n", req_id);
                        requeued = this->fuota->requeue_current_fuota_request_for_retry(req_id);
                    }

                    if (!requeued)
                    {
                        this->print_and_log("Gateway Disconnect Req %u: Requeue failed at runtime; deciding fallback\n", req_id);
                        int active_count = this->get_active_request_count_by_reqid(req_id);
                        if (active_count > 1)
                        {
                            this->print_and_log("Gateway Disconnect Req %u: Other active requests exist; preserving gateway-disconnected status for later retry\n", req_id);
                            status = FuotaProgStatus::GATEWAY_DISCONNECTED;
                            error_code = 3;
                        }
                        else
                        {
                            this->print_and_log("Gateway Disconnect Req %u: No other active requests; marking final failure\n", req_id);
                            status = FuotaProgStatus::RESUME_REQUEST_FAILED;
                            error_code = 0;
                            queue_round_attempt = 0;
                        }
                    }
                    else
                    {
                        this->print_and_log("Req %u: Successfully requeued to tail for later retry (queue_round=%d, attempts=%d)\n", req_id, queue_round_attempt, no_of_attempts);
                    }
                }
            }
        }
        else
        {
            // Non-active → preserve state in DB; do not change counters here
            this->print_and_log("Req %u: Non-active, preserving state for later processing\n", req_id);
        }
    }
    // ============================================================
    // 🔄 IN PROGRESS (NO CHANGE)
    // ============================================================
    else if (error_code == 1)
    {
        this->print_and_log("Req %u: In progress\n", req_id);
    }
    // ============================================================
    // ✅ SUCCESS / PROGRESS
    // ============================================================
    else if (error_code == 2)
    {
        no_of_attempts = 0;
        queue_round_attempt = 0;

        this->print_and_log("Req %u: Success → reset counters\n", req_id);
    }

    // ============================================================
    // 🔥 FINAL UPDATE QUERY
    // ============================================================
    snprintf(query_buffer, 512, "UPDATE dlms_fuota_upload "
                                "SET upload_status=%d, error_code=%d, no_of_attempts=%d, queue_round_attempt=%d, uploaded_time='%s' "
                                "WHERE request_id=%u",
             status, error_code, no_of_attempts, queue_round_attempt, server_time.c_str(), req_id);

    int ret = this->execute_query(query_buffer);

    this->print_and_log("Update status ret=%d\n", ret);

    return ret;
}

int MySqlDatabase::get_active_request_count_by_reqid(unsigned int req_id)
{
    this->print_and_log("Function: %s\n", __FUNCTION__);
    int count = 0;
    char query[1024] = {0};

    snprintf(query, sizeof(query),
             "SELECT COUNT(*) FROM dlms_fuota_upload "
             "WHERE group_id = (SELECT group_id FROM dlms_fuota_upload WHERE request_id = %u) "
             "AND NOT ("
             "   (upload_status IN (21,18) AND error_code = 2) "
             "   OR "
             "   (error_code = 0)"
             ")",
             req_id);

    if (this->execute_query(query) == FAILURE)
        return 0;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (res)
    {
        MYSQL_ROW row = mysql_fetch_row(res);
        if (row && row[0])
            count = atoi(row[0]);

        mysql_free_result(res);
    }

    return count;
}

int MySqlDatabase::update_ondemand_Meter_Fuota_upload_status(char *query_buffer, unsigned int req_id, int status, int error_code)
{
    std::string server_time;
    Client::client_get_time(server_time, 2);

    sprintf(query_buffer, "UPDATE dlms_meter_fuota_upload  SET upload_status = %d, error_code = %d, uploaded_time = '%s' WHERE request_id = %u", status, error_code, server_time.c_str(), req_id);

    // sprintf(query_buffer, "UPDATE dlms_fuota_upload  SET upload_status = %d, error_code = %d,no_of_attempts =%d ,uploaded_time = '%s' WHERE request_id = %u", status, error_code, no_of_attempts, server_time.c_str(), req_id);

    int ret = this->execute_query(query_buffer);

    if (ret == FAILURE)
    {
        this->print_and_log("FUOTA status update failed, storing pending query\n");
    }

    this->print_and_log("ret update_ondemand fuotaupload_status = %d\n", ret);
    return ret;
}

/*
 * Once fuota done/Failure reset the fuota sync status flag for further requests to be allowed
 */
int MySqlDatabase::update_fuota_upload_sync_status(char *query_buffer, unsigned char *gateway_id)
{
    std::string server_time;
    Client::client_get_time(server_time, 2);

    char gateway_id_str[17]{0};
    memcpy(gateway_id_str, gateway_id, 16);

    snprintf(query_buffer, 512, "UPDATE odm_fuota_status_flag  SET fuota_status_flag = 0, last_update_time = '%s'  WHERE gateway_id = '%s'", server_time.c_str(), gateway_id_str);

    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("FUOTA sync status update failed\n");
        return FAILURE;
    }
    return SUCCESS;
}

bool MySqlDatabase::check_for_meter_fuota_resume(char *gateway_id, std::queue<std::vector<uint8_t>> &Meter_FUOTA, std::string &current_group_id)
{
    char query_buffer[1024] = {0};
    MYSQL_RES *result = nullptr;
    MYSQL_ROW row;

    this->print_and_log("check_for_meter_fuota_resume Start\n");

    // ── 1. Query pending / resumable Meter FUOTA requests ────────────────────
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT t1.request_command, t1.group_id "
             "FROM dlms_meter_fuota_upload t1 "
             "WHERE t1.gateway_id = '%s' "
             "  AND t1.upload_status IN (5,6,7,9,10,11,13,14,15) "
             "  AND t1.error_code = 1 "
             "  AND ( "
             "      t1.uploaded_time >= NOW() - INTERVAL 30 MINUTE "
             "      OR "
             "      ( t1.uploaded_time IS NULL "
             "        AND EXISTS ( "
             "            SELECT 1 FROM dlms_meter_fuota_upload t2 "
             "            WHERE t2.gateway_id = t1.gateway_id "
             "              AND t2.group_id = t1.group_id "
             "              AND t2.uploaded_time >= NOW() - INTERVAL 30 MINUTE "
             "        ) "
             "      ) "
             "  ) "
             "ORDER BY t1.group_id ASC, t1.request_id ASC;",
             gateway_id);
    this->print_and_log("Query: %s\n", query_buffer);

    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("❌ Meter FUOTA resume check query failed.\n");
        return FAILURE;
    }

    this->print_and_log("Query executed successfully.\n");

    // ── 2. Store result ───────────────────────────────────────────────────────
    result = mysql_store_result(this->mysql);

    if (result == nullptr)
    {
        this->print_and_log("❌ mysql_store_result returned NULL for Meter FUOTA check.\n");
        return FAILURE;
    }

    uint64_t num_rows = mysql_num_rows(result);

    // ── 3. No pending jobs ────────────────────────────────────────────────────
    if (num_rows == 0)
    {
        this->print_and_log("ℹ️  No pending Meter FUOTA requests found for gateway: %s\n", gateway_id);
        mysql_free_result(result);
        result = nullptr;
        return SUCCESS;
    }

    // ── 4. Queue each request_command into Meter_FUOTA ───────────────────────
    this->print_and_log("✅ Found %llu pending Meter FUOTA request(s). Queuing for resume...\n",
                        (unsigned long long)num_rows);

    while ((row = mysql_fetch_row(result)) != nullptr)
    {
        if (row[0] != nullptr && row[1] != nullptr)
        {
            // Convert the request_command string to vector<uint8_t>
            const char *cmd_str = row[0];
            std::vector<uint8_t> cmd_bytes(cmd_str, cmd_str + strlen(cmd_str));

            Meter_FUOTA.push(cmd_bytes);
            current_group_id = row[1];

            this->print_and_log("Queued group_id: %s\n", current_group_id.c_str());

            this->print_and_log("✅ Queued Meter FUOTA: %s\n", cmd_str);
        }
        else
        {
            this->print_and_log("⚠️  Skipped a row with NULL request_command.\n");
        }
    }

    // ── 5. Cleanup ────────────────────────────────────────────────────────────
    mysql_free_result(result);
    result = nullptr;

    this->print_and_log("check_for_meter_fuota_resume End — Total queued: %zu\n", Meter_FUOTA.size());

    return SUCCESS;
}

bool MySqlDatabase::check_for_pending_firmware_reads(char *gateway_id, std::string &current_group_id)
{
    char query_buf[512] = {0};
    snprintf(query_buf, sizeof(query_buf),
             "SELECT DISTINCT group_id FROM dlms_meter_fuota_upload "
             "WHERE gateway_id = '%s' AND upload_status = 17 AND error_code = 1 "
             "ORDER BY request_id ASC LIMIT 1;",
             gateway_id);

    if (this->execute_query(query_buf) != SUCCESS)
    {
        this->print_and_log("(%s) -> [FUOTA] status-17 group_id query failed\n", gateway_id);
        return FAILURE;
    }

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
    {
        this->print_and_log("(%s) -> [FUOTA] mysql_store_result returned NULL for status-17 check\n", gateway_id);
        return FAILURE;
    }

    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row || !row[0])
    {
        this->print_and_log("(%s) -> [FUOTA] No requests at status 17/error_code 1 for this gateway\n", gateway_id);
        mysql_free_result(res);
        return FAILURE;
    }

    current_group_id = row[0];
    mysql_free_result(res);

    this->print_and_log("(%s) -> [FUOTA] Found group_id=%s at status 17/error_code 1\n", gateway_id, current_group_id.c_str());
    return SUCCESS;
}

bool MySqlDatabase::check_for_fuota_resume(const char *gateway_id, std::string &out_request_command, Client *client)
{
    this->print_and_log("%s Start\n", __FUNCTION__);

    if (!gateway_id || !client)
        return false;

    char query_buffer[1024] = {0};

    /*
     * CASE 1:
     * uploaded within 30 min & valid status
     *
     * CASE 2:
     * upload_status=5 AND uploaded_time NULL
     * AND schedule_time within ±30 min
     */

    snprintf(query_buffer, sizeof(query_buffer), "SELECT request_id, request_command, no_of_attempts, queue_round_attempt FROM dlms_fuota_upload WHERE gateway_id = '%s' AND error_code != 0 AND ((uploaded_time >= NOW() - INTERVAL 30 MINUTE  AND upload_status NOT IN (0, 1, 2, 3, 4, 17, 18, 19, 20, 21, 23, 25, 28,29,30,31)) OR (upload_status = 5  AND uploaded_time IS NULL AND schedule_time BETWEEN NOW() - INTERVAL 30 MINUTE AND NOW() + INTERVAL 30 MINUTE) OR (upload_status IN (23,27) AND uploaded_time BETWEEN NOW() - INTERVAL 30 MINUTE AND NOW() )) ORDER BY group_id ASC, request_id ASC;", gateway_id);

    if (execute_query(query_buffer) == FAILURE)
        return false;

    MYSQL_RES *result = mysql_store_result(mysql);
    if (!result)
        return false;

    struct ResumeRow
    {
        unsigned int req_id;
        int no_of_attempts;
        int queue_round_attempt;
        std::string request_command;
    };

    std::vector<ResumeRow> rows;
    MYSQL_ROW row;
    const int MAX_ATTEMPTS = 3;

    while ((row = mysql_fetch_row(result)) != nullptr)
    {
        if (!row[1])
            continue;

        unsigned int req_id = row[0] ? static_cast<unsigned int>(atoi(row[0])) : 0;
        int no_of_attempts = row[2] ? atoi(row[2]) : 0;
        int queue_round_attempt = row[3] ? atoi(row[3]) : 0;
        rows.push_back({req_id, no_of_attempts, queue_round_attempt, std::string(row[1])});
    }

    mysql_free_result(result);

    if (rows.empty())
        return false;

    bool has_non_exhausted_request = false;
    for (const auto &entry : rows)
    {
        if (entry.no_of_attempts < MAX_ATTEMPTS)
        {
            has_non_exhausted_request = true;
            break;
        }
    }

    // 07082026
    //  if (!has_non_exhausted_request)
    //  {
    //      this->print_and_log("All pending FUOTA requests have reached max attempts; terminalizing them instead of retrying endlessly\n");
    //      for (const auto &entry : rows)
    //      {
    //          snprintf(query_buffer, sizeof(query_buffer), "UPDATE dlms_fuota_upload SET upload_status = 25, error_code = 0, no_of_attempts = %d WHERE request_id = %u", entry.no_of_attempts, entry.req_id);
    //          this->execute_query(query_buffer);
    //          this->print_and_log("Terminalizing request_id %u with no_of_attempts=%d\n", entry.req_id, entry.no_of_attempts);
    //      }
    //      return false;
    //  }

    std::sort(rows.begin(), rows.end(), [MAX_ATTEMPTS](const ResumeRow &a, const ResumeRow &b) {
        const bool a_exhausted = a.no_of_attempts >= MAX_ATTEMPTS;
        const bool b_exhausted = b.no_of_attempts >= MAX_ATTEMPTS;
        if (a_exhausted != b_exhausted)
            return !a_exhausted;

        if (a.queue_round_attempt != b.queue_round_attempt)
            return a.queue_round_attempt < b.queue_round_attempt;

        // Within the same round, prefer requests that already used more immediate retries.
        // This prevents newly requeued requests from overtaking older same-round requests.
        if (a.no_of_attempts != b.no_of_attempts)
            return a.no_of_attempts > b.no_of_attempts;

        return a.req_id < b.req_id; });

    bool found_pending_fuota = false;
    const ResumeRow *selected_entry = nullptr;
    const bool has_multiple_pending_requests = rows.size() > 1;

    for (const auto &entry : rows)
    {
        client->print_and_log("Evaluating FUOTA request_id %u with no_of_attempts %d\n", entry.req_id, entry.no_of_attempts);
        if (entry.no_of_attempts < MAX_ATTEMPTS)
        {
            if (!found_pending_fuota)
            {
                selected_entry = &entry;
                found_pending_fuota = true;
            }
            continue;
        }
    }

    if (selected_entry)
    {
        for (const auto &entry : rows)
        {
            if (&entry == selected_entry)
            {
                snprintf(query_buffer, sizeof(query_buffer), "UPDATE dlms_fuota_upload SET no_of_attempts = %d WHERE request_id = %u", entry.no_of_attempts, entry.req_id);
                if (this->execute_query(query_buffer) == FAILURE)
                {
                    this->print_and_log("Failed to update no_of_attempts for request_id %u\n", entry.req_id);
                }
                this->print_and_log("Preserving no_of_attempts for request_id %u at %d\n", entry.req_id, entry.no_of_attempts);

                out_request_command = entry.request_command;
                this->print_and_log("==== Resuming FUOTA ====\nCommand: %s\n", out_request_command.c_str());
                client->resume_pendingfuota(out_request_command);
                continue;
            }

            if (entry.no_of_attempts >= MAX_ATTEMPTS)
            {
                if (has_multiple_pending_requests)
                {
                    this->print_and_log("Deferring FUOTA request_id %u for later cyclic retry (attempts=%d)\n", entry.req_id, entry.no_of_attempts);
                    client->resume_pendingfuota(entry.request_command);
                    this->print_and_log("Enqueued queued request_id %u for later resume\n", entry.req_id);
                }
                else
                {
                    this->print_and_log("Single exhausted FUOTA request_id %u; terminating resume without requeueing\n", entry.req_id);
                }
            }
            else if (has_multiple_pending_requests)
            {
                client->resume_pendingfuota(entry.request_command);
                this->print_and_log("Enqueued queued request_id %u for later resume\n", entry.req_id);
            }
        }
    }
    else
    {
        for (const auto &entry : rows)
        {
            if (entry.no_of_attempts >= MAX_ATTEMPTS)
            {
                if (has_multiple_pending_requests)
                {
                    this->print_and_log("Deferring FUOTA request_id %u for later cyclic retry (attempts=%d)\n", entry.req_id, entry.no_of_attempts);
                    client->resume_pendingfuota(entry.request_command);
                    this->print_and_log("Enqueued queued request_id %u for later resume\n", entry.req_id);
                }
                else
                {
                    this->print_and_log("Single exhausted FUOTA request_id %u; terminating resume without requeueing\n", entry.req_id);
                }
            }
            else if (has_multiple_pending_requests)
            {
                client->resume_pendingfuota(entry.request_command);
                this->print_and_log("Enqueued queued request_id %u for later resume\n", entry.req_id);
            }
        }
    }
    return found_pending_fuota;
}

int MySqlDatabase::update_rf_internal_firmwareversion_to_meterdetails_upon_fuota(char *query_buffer, unsigned char *dcuid, unsigned char *meter_mac_address, const char *fw_version)
{
    if (!dcuid || !fw_version || !query_buffer || !meter_mac_address)
        return FAILURE;

    this->print_and_log("%s invoked\n", __FUNCTION__);

    char mac_str[20] = {0};

    snprintf(mac_str, sizeof(mac_str), "3CC1F601%02X%02X%02X%02X", meter_mac_address[4], meter_mac_address[5], meter_mac_address[6], meter_mac_address[7]);

    snprintf(query_buffer, 512, "UPDATE meter_details SET rf_module_internal_fw_version = '%s' WHERE meter_mac_address = '%s' AND gateway_id = '%s'; ", fw_version, mac_str, dcuid);

    this->print_and_log("Executing Query: %s\n", query_buffer);

    if (!check_and_reconnect())
        return FAILURE;

    std::lock_guard<std::mutex> lock(this->mysql_mutex);

    if (mysql_query(this->mysql, query_buffer) != 0)
    {
        this->print_and_log("MySQL Error: %s\n", mysql_error(this->mysql));
        return FAILURE;
    }

    return SUCCESS;
}

int MySqlDatabase::insert_cycle_activity_record(const char *gateway_id, const char *activity_type, uint8_t activity_status, const char *remarks)
{
    char query[2048] = {};

    snprintf(query,
             sizeof(query),
             "INSERT INTO cycle_activity_record "
             "(gateway_id, activity_type, activity_status, remarks) "
             "VALUES "
             "('%s', '%s', %d, '%s')",
             gateway_id,
             activity_type,
             activity_status,
             (remarks != nullptr) ? remarks : "");

    this->print_and_log(
        "[%s] Inserting cycle activity record | "
        "GW=%s TYPE=%s STATUS=%d REMARKS=%s\n",
        __FUNCTION__,
        gateway_id,
        activity_type,
        activity_status,
        (remarks != nullptr) ? remarks : "");

    if (this->execute_query(query) == FAILURE)
    {
        this->print_and_log(
            "[%s] Failed to insert cycle activity record\n",
            __FUNCTION__);

        return FAILURE;
    }

    // Keep only latest 200 records
    memset(query, 0, sizeof(query));

    snprintf(query,
             sizeof(query),
             "DELETE FROM cycle_activity_record "
             "WHERE id NOT IN ("
             "    SELECT id FROM ("
             "        SELECT id "
             "        FROM cycle_activity_record "
             "        ORDER BY created_at DESC "
             "        LIMIT 200"
             "    ) AS latest_records"
             ")");

    if (this->execute_query(query) == FAILURE)
    {
        this->print_and_log(
            "[%s] Failed to cleanup old cycle activity records\n",
            __FUNCTION__);
    }

    this->print_and_log(
        "[%s] Cycle activity record inserted successfully\n",
        __FUNCTION__);

    return SUCCESS;
}

/*========================METER FUOTA RELATED=========================*/

void MySqlDatabase::dlms_meter_fuota_upload(unsigned int req_id, int status, int error_code)
{
    char query_buffer[1024] = {0};
    std::string server_time;
    Client::client_get_time(server_time, 2);

    if (status == WAITING_OF_ACTIVATE_STS)
    {
        sprintf(query_buffer, "UPDATE dlms_meter_fuota_upload SET upload_status = %d, error_code = %d, uploaded_time = '%s',firmware_activation_time_stamp = '%s' WHERE request_id = %u", status, error_code, server_time.c_str(), server_time.c_str(), req_id);
    }
    else
    {
        sprintf(query_buffer, "UPDATE dlms_meter_fuota_upload SET upload_status = %d, error_code = %d, uploaded_time = '%s' WHERE request_id = %u", status, error_code, server_time.c_str(), req_id);
    }

    int ret = this->execute_query(query_buffer);

    if (ret == FAILURE)
    {
        this->print_and_log("❌METER FUOTA UPLOAD STATUS QUERYFAILED\n");
    }

    this->print_and_log("✅METER FUOTA UPLOAD STATUS QUERY SUCCESS\n");
}

std::vector<std::string> MySqlDatabase::get_network_nodes_from_source_route_table(const std::string &gateway_id)
{
    std::vector<std::string> nodes;

    if (gateway_id.empty())
    {
        this->print_and_log("[DB ERROR] gateway_id is empty\n");
        return nodes;
    }

    // ✅ STEP 1: Fetch route_path and hop_count for this gateway
    char query_buffer[512];
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT hop_count, path "
             "FROM source_route_network "
             "WHERE gateway_id='%s' and disconnected_from_gateway = 0 "
             "ORDER BY hop_count DESC;",
             gateway_id.c_str());

    int qres = this->execute_query(query_buffer);
    if (qres == FAILURE)
    {
        this->print_and_log("[DB ERROR] Query failed for gateway: %s\n", gateway_id.c_str());
        return nodes;
    }

    // ✅ STEP 2: Store and validate result set
    MYSQL_RES *result = mysql_store_result(this->mysql);
    if (!result)
    {
        this->print_and_log("[DB ERROR] mysql_store_result failed for gateway: %s\n", gateway_id.c_str());
        return nodes;
    }

    // ✅ STEP 3: Parse each route_path → extract last 8 chars per 16-char MAC segment
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result)) != NULL)
    {
        if (!row[0] || !row[1])
            continue;

        int hop_count = atoi(row[0]);
        std::string route_path = std::string(row[1]);

        // Each full MAC in the path is 16 hex characters
        // We extract the last 8 chars (4 bytes) from each 16-char MAC segment
        // e.g. "3CC1F60100000048"               → "00000048"
        // e.g. "3CC1F601000000483CC1F60100000018" → "0000004800000018"

        const int FULL_MAC_LEN = 16; // full MAC = 16 hex chars
        const int SHORT_MAC_LEN = 8; // last 8 hex chars we care about

        // Validate route_path length matches expected hop count
        int expected_len = hop_count * FULL_MAC_LEN;
        if ((int)route_path.length() != expected_len)
        {
            this->print_and_log("[DB WARN] route_path length %zu != expected %d for hop_count=%d, skipping\n",
                                route_path.length(), expected_len, hop_count);
            continue;
        }

        // Extract last 8 chars from each 16-char MAC block and concatenate
        std::string extracted = "";
        for (int i = 0; i < hop_count; i++)
        {
            std::string full_mac = route_path.substr(i * FULL_MAC_LEN, FULL_MAC_LEN);
            std::string short_mac = full_mac.substr(FULL_MAC_LEN - SHORT_MAC_LEN); // last 8 chars
            extracted += short_mac;
        }

        // Avoid duplicates
        if (std::find(nodes.begin(), nodes.end(), extracted) == nodes.end())
        {
            nodes.emplace_back(extracted);
            this->print_and_log("[DB] route_path='%s' → extracted='%s'\n",
                                route_path.c_str(), extracted.c_str());
        }
    }

    mysql_free_result(result);

    // ✅ STEP 4: Log result summary
    if (nodes.empty())
    {
        this->print_and_log("[DB] No network nodes found for gateway: %s\n", gateway_id.c_str());
    }
    else
    {
        this->print_and_log("[DB] Found %zu network node(s) for gateway: %s\n",
                            nodes.size(), gateway_id.c_str());
        for (size_t i = 0; i < nodes.size(); i++)
        {
            this->print_and_log("[DB]   [%zu] Extracted MAC(s): %s\n", i + 1, nodes[i].c_str());
        }
    }

    return nodes;
}

std::vector<std::string> MySqlDatabase::get_alternate_routes_for_node(const std::string &gateway_id, const std::string &dest_short)
{
    std::vector<std::string> alternate_routes;
    const int MAX_ALT_PATHS = 2;

    if (gateway_id.empty() || dest_short.empty())
    {
        this->print_and_log("[DB ERROR] gateway_id or dest_short is empty\n");
        return alternate_routes;
    }

    // Use LIKE '%dest_short' to match node_mac ending with the short MAC
    // e.g. dest_short="00000018" matches node_mac="3CC1F60100000018"
    char query_buffer[512];
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT hop_count, path "
             "FROM alternate_source_route_network "
             "WHERE gateway_id='%s' AND node_mac LIKE '%%%s' "
             "ORDER BY hop_count ASC "
             "LIMIT %d;",
             gateway_id.c_str(), dest_short.c_str(), MAX_ALT_PATHS);

    int qres = this->execute_query(query_buffer);
    if (qres == FAILURE)
    {
        this->print_and_log("[DB ERROR] Alternate route query failed for node: %s\n",
                            dest_short.c_str());
        return alternate_routes;
    }

    MYSQL_RES *result = mysql_store_result(this->mysql);
    if (!result)
    {
        this->print_and_log("[DB ERROR] mysql_store_result failed for node: %s\n",
                            dest_short.c_str());
        return alternate_routes;
    }

    const int FULL_MAC_LEN = 16;
    const int SHORT_MAC_LEN = 8;

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result)) != NULL)
    {
        if (!row[0] || !row[1])
            continue;

        int hop_count = atoi(row[0]);
        std::string route_path = std::string(row[1]);

        int expected_len = hop_count * FULL_MAC_LEN;
        if ((int)route_path.length() != expected_len)
        {
            this->print_and_log(
                "[DB WARN] route_path length %zu != expected %d for hop=%d, skipping\n",
                route_path.length(), expected_len, hop_count);
            continue;
        }

        // Extract last 8 chars per 16-char MAC block → same as primary path format
        // e.g. "3CC1F601000000463CC1F60100000018" → "0000004600000018"
        std::string extracted = "";
        for (int i = 0; i < hop_count; i++)
        {
            std::string full_mac = route_path.substr(i * FULL_MAC_LEN, FULL_MAC_LEN);
            std::string short_mac = full_mac.substr(FULL_MAC_LEN - SHORT_MAC_LEN);
            extracted += short_mac;
        }

        alternate_routes.emplace_back(extracted);
        this->print_and_log("[DB] Alternate route for node %s: %s\n",
                            dest_short.c_str(), extracted.c_str());
    }

    mysql_free_result(result);

    this->print_and_log("[DB] Found %zu alternate route(s) for node: %s\n",
                        alternate_routes.size(), dest_short.c_str());
    return alternate_routes;
}

int MySqlDatabase::update_fw_version_to_db(const std::string &fw_version, const std::string &meter_target_mac, const std::string &gateway_id)
{
    this->print_and_log(" (%s) -> %s\n", gateway_id.c_str(), __FUNCTION__);

    if (fw_version.empty() || meter_target_mac.empty())
    {
        this->print_and_log("[DB][ERROR] fw_version or meter_target_mac is empty\n");
        return FAILURE;
    }

    char query_buffer[512] = {0};

    /* --- update meter_details --- */
    snprintf(query_buffer, sizeof(query_buffer),
             "UPDATE meter_details SET meter_firmware_version = '%s', "
             "last_download_time = '%s' "
             "WHERE meter_mac_address = '%s';",
             fw_version.c_str(),
             this->now().c_str(),
             meter_target_mac.c_str());

    this->print_and_log("[DB] meter_details query: %s\n", query_buffer);

    if (this->execute_query(query_buffer) != SUCCESS)
    {
        this->print_and_log("[DB][ERROR] Failed to update meter_details for MAC=%s\n",
                            meter_target_mac.c_str());
        return FAILURE;
    }

    /* --- update name_plate_data --- */
    snprintf(query_buffer, sizeof(query_buffer),
             "UPDATE name_plate_data SET firmware_version_for_meter = '%s', "
             "last_download_time = '%s' "
             "WHERE meter_mac_address = '%s';",
             fw_version.c_str(),
             this->now().c_str(),
             meter_target_mac.c_str());

    this->print_and_log("[DB] name_plate_data query: %s\n", query_buffer);

    if (this->execute_query(query_buffer) != SUCCESS)
    {
        this->print_and_log("[DB][ERROR] Failed to update name_plate_data for MAC=%s\n",
                            meter_target_mac.c_str());
        return FAILURE;
    }

    this->print_and_log("[DB][SUCCESS] MAC=%s firmware_version=%s last_download_time=%s\n",
                        meter_target_mac.c_str(),
                        fw_version.c_str(),
                        this->now().c_str());

    return SUCCESS;
}

int MySqlDatabase::check_and_resume_meter_fuota_activation(const std::string &gateway_id, Client &client, int request_id)
{
    char query_buffer[1024] = {0};
    MYSQL_RES *result = nullptr;
    MYSQL_ROW row;
    uint8_t buf[1024] = {0};
    int len = 0;

    const bool resume_specific_request = (request_id >= 0);

    this->print_and_log("(%s) -> check_and_resume_meter_fuota_activation Start (request_id=%d)\n",
                        gateway_id.c_str(), request_id);

    // ── 1. Query: upload_status=16 AND error_code = 1 ──────────────────────────────

    if (resume_specific_request)
    {
        snprintf(query_buffer, sizeof(query_buffer),
                 "SELECT request_id, request_command, meter_sl_no "
                 "FROM dlms_meter_fuota_upload "
                 "WHERE gateway_id = '%s' "
                 "AND request_id = %d "
                 "AND upload_status = 16 "
                 "AND error_code = 1;",
                 gateway_id.c_str(), request_id);
    }
    else
    {
        snprintf(query_buffer, sizeof(query_buffer),
                 "SELECT request_id, request_command, meter_sl_no "
                 "FROM dlms_meter_fuota_upload "
                 "WHERE gateway_id = '%s' "
                 "AND upload_status = 16 "
                 "AND error_code = 1;",
                 gateway_id.c_str());
    }

    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("(%s) -> ❌ Activation status check query failed.\n",
                            gateway_id.c_str());
        return FAILURE;
    }

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        result = mysql_store_result(this->mysql);
    }

    if (result == nullptr)
    {
        this->print_and_log("(%s) -> ❌ mysql_store_result returned NULL.\n",
                            gateway_id.c_str());
        return FAILURE;
    }

    if (mysql_num_rows(result) == 0)
    {
        if (resume_specific_request)
        {
            this->print_and_log("(%s) -> ℹ️  request_id=%d not yet eligible for activation "
                                "(status != 16). Skipping.\n",
                                gateway_id.c_str(), request_id);
        }
        else
        {
            this->print_and_log("(%s) -> ℹ️  No pending activation found "
                                "(status != 16). Skipping.\n",
                                gateway_id.c_str());
        }
        {
            std::lock_guard<std::mutex> lock(this->mysql_mutex);
            mysql_free_result(result);
        }
        result = nullptr;
        return FAILURE;
    }

    // ── 2. Fetch fields from result ───────────────────────────────────────────
    row = mysql_fetch_row(result);

    if (row == nullptr || row[0] == nullptr || row[1] == nullptr || row[2] == nullptr)
    {
        this->print_and_log("(%s) -> ❌ Failed to fetch row fields.\n",
                            gateway_id.c_str());
        {
            std::lock_guard<std::mutex> lock(this->mysql_mutex);
            mysql_free_result(result);
        }
        result = nullptr;
        return FAILURE;
    }

    // col 0 → request_id. When a specific request_id was requested this is
    // just a confirmation (the WHERE clause already pinned it); when none
    // was requested (backstop path) this tells us which row we picked up.
    request_id = atoi(row[0]);

    client.meter_req_id = request_id;

    // Parse request_command → extract route_string
    // Format: "req_id:gw_id:path_count:routes:data_type:filename"
    //          [0]    [1]   [2]        [3]    [4]        [5]
    std::string request_command(row[1]); // col 1 → request_command
    std::vector<std::string> cmd_parts = client.split(request_command, ':');

    if (cmd_parts.size() < 6)
    {
        this->print_and_log("(%s) -> ❌ Malformed request_command: %s\n",
                            gateway_id.c_str(), request_command.c_str());
        {
            std::lock_guard<std::mutex> lock(this->mysql_mutex);
            mysql_free_result(result);
        }
        result = nullptr;
        return FAILURE;
    }

    // Restore route_string and target MAC needed by handle_send_activate_cmd
    // and handle_read_and_compare_FW_version
    client.fuota->route_string = cmd_parts[3];                                                                                                // routes (semicolon-separated)
    client.fuota->meter_target_mac = std::string(row[2]);                                                                                     // col 2 → meter_mac_address
    client.fuota->pan_source_addr = "0000" + cmd_parts[1].substr(cmd_parts[1].length() - 4) + cmd_parts[1].substr(cmd_parts[1].length() - 8); // store pan & source address

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        mysql_free_result(result);
    }
    result = nullptr;

    this->print_and_log("(%s) -> ✅ Activation condition met | "
                        "request_id=%d route=%s target_mac=%s pan_source_addr=%s\n",
                        gateway_id.c_str(),
                        request_id,
                        client.fuota->route_string.c_str(),
                        client.fuota->meter_target_mac.c_str(),
                        client.fuota->pan_source_addr.c_str());

    // ── 3. SEND_ACTIVATE_CMD ──────────────────────────────────────────────────
    this->print_and_log("(%s) -> State: SEND_ACTIVATE_STATUS_CMD\n", gateway_id.c_str());

    this->dlms_meter_fuota_upload(request_id, GET_ACTIVATE_STS, 1);

    int ret = client.fuota->handle_send_activate_cmd(buf, len, request_id);
    if (ret == FAILURE)
    {
        this->print_and_log("(%s) -> ❌ FUOTA sequence failed during SEND_ACTIVATE_STATUS_CMD\n",
                            gateway_id.c_str());
        this->dlms_meter_fuota_upload(request_id, GET_ACTIVATE_STS, 0);
        return ACTIVATION_FAILED;
    }
    else if (ret == POLL_TIMEOUT)
    {
        this->print_and_log("(%s) -> ❌ POLL TIMEOUT NO RESPONSE FROM GATEWAY\n",
                            gateway_id.c_str());
        return POLL_TIMEOUT;
    }

    this->print_and_log("(%s) -> ✅ SEND_ACTIVATE_CMD completed. \n",
                        gateway_id.c_str());

    return SUCCESS;
}

//===========================================added by Amith KN 26/06/26===============================================//
int MySqlDatabase::resync_pending_activations_from_db(const std::string &gateway_id, std::priority_queue<ActivationTimer, std::vector<ActivationTimer>, std::greater<ActivationTimer>> &out_queue, std::mutex &queue_mutex)
{
    // 1) Query DB for ALL upload_status=16 rows for this gateway
    char query_buffer[1024];
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT request_id, "
             "       UNIX_TIMESTAMP(firmware_activation_time_stamp) AS fire_unix "
             "FROM dlms_meter_fuota_upload "
             "WHERE gateway_id = '%s' "
             "  AND upload_status = 16 "
             "  AND firmware_activation_time_stamp IS NOT NULL;",
             gateway_id.c_str());

    if (execute_query(query_buffer) == FAILURE)
        return FAILURE;

    MYSQL_RES *result;
    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        result = mysql_store_result(this->mysql);
    }
    if (!result)
        return FAILURE;

    // 2) Rebuild the queue (drops stale entries from previous runs)
    std::lock_guard<std::mutex> qlock(queue_mutex);

    // Drain old entries that belong to this gateway
    // (We can't selectively drain a priority_queue, so we copy-filter-pop-push)
    std::vector<ActivationTimer> keep;
    while (!out_queue.empty())
    {
        // Keep entries from OTHER gateways (if multi-gateway)
        // For single-gateway, just clear all
        out_queue.pop();
    }

    // 3) Insert fresh entries from DB
    MYSQL_ROW row;
    int resynced = 0;

    // ===== (fixed by Amith KN 30/06/26) =====
    // BUG: `firmware_activation_time_stamp` is a wall-clock (Unix) timestamp,
    // but std::chrono::steady_clock has no defined relationship to wall-clock
    // time (it's commonly time-since-boot). Constructing a steady_clock
    // time_point directly from a Unix-epoch duration is undefined/meaningless
    // and was producing wildly wrong fire times after a restart. Convert by
    // computing how many seconds remain (or have elapsed) between the DB's
    // Unix "now" and the fire time, then apply that same delta to
    // steady_clock::now().
    time_t db_now_unix = time(nullptr);
    auto steady_now = std::chrono::steady_clock::now();

    while ((row = mysql_fetch_row(result)))
    {
        if (!row[0] || !row[1])
            continue;
        int req_id = atoi(row[0]);
        long long issue_unix = atoll(row[1]);       // firmware_activation_time_stamp = activation ISSUE time, not fire time
        long long fire_unix = issue_unix + 20 * 60; // issue + 20 min
        // NOTE: this flat +20min does not account for the per-hop stagger
        // ACTIVATION PHASE 2 now applies (hop N -> +20+N min). The hop count
        // isn't persisted anywhere this query can see, so a resync after a
        // restart currently falls back to the un-staggered 20-minute floor
        // for every request. Acceptable as a safety floor (it never fires
        // EARLY), but it loses the intended hop ordering on resync — flagging
        // as a known follow-up, not fixed here.

        long long delta_seconds = fire_unix - static_cast<long long>(db_now_unix);

        ActivationTimer t;
        t.request_id = req_id;
        t.fire_time = steady_now + std::chrono::seconds(delta_seconds);

        // delta_seconds may already be negative (deadline passed while the
        // process was down) — that's fine, it just lets the timer thread
        // fire it immediately rather than skipping it.
        out_queue.push(t);
        resynced++;
    }

    mysql_free_result(result);
    print_and_log("(%s) -> resync_pending_activations: %d entries\n",
                  gateway_id.c_str(), resynced);
    return resynced;
}

//==========================================================================================================//

int MySqlDatabase::get_fuota_status_flag(const std::string &gateway_id, uint8_t &fuota_status_flag)
{
    char query_buffer[512] = {0};
    MYSQL_RES *result = nullptr;
    MYSQL_ROW row;

    this->print_and_log("(%s) -> get_fuota_status_flag Start\n", gateway_id.c_str());

    // ── 1. Read fuota_status_flag from odm_fuota_status_flag ─────────────────
    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT fuota_status_flag "
             "FROM odm_fuota_status_flag "
             "WHERE gateway_id = '%s' "
             "LIMIT 1;",
             gateway_id.c_str());

    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("(%s) -> ❌ Query execution failed\n", gateway_id.c_str());
        return FAILURE;
    }

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        if (!this->mysql)
        {
            this->print_and_log("(%s) -> ❌ MySQL handle null before store_result\n", gateway_id.c_str());
            return FAILURE;
        }
        result = mysql_store_result(this->mysql);
    }

    if (result == nullptr)
    {
        this->print_and_log("(%s) -> ❌ mysql_store_result returned NULL\n", gateway_id.c_str());
        return FAILURE;
    }

    if (mysql_num_rows(result) == 0)
    {
        this->print_and_log("(%s) -> ⚠️ No record found in odm_fuota_status_flag\n", gateway_id.c_str());
        mysql_free_result(result);
        return FAILURE;
    }

    row = mysql_fetch_row(result);

    if (row == nullptr || row[0] == nullptr)
    {
        this->print_and_log("(%s) -> ❌ Failed to fetch fuota_status_flag\n", gateway_id.c_str());
        mysql_free_result(result);
        return FAILURE;
    }

    fuota_status_flag = atoi(row[0]);
    mysql_free_result(result);
    result = nullptr;

    this->print_and_log("(%s) -> ✅ fuota_status_flag = %d\n",
                        gateway_id.c_str(), fuota_status_flag);

    // ── 2. Verify a pending activation row exists (upload_status = 16) ────────
    // Only return SUCCESS when the FUOTA flag is set AND there is actually a
    // row in dlms_meter_fuota_upload with upload_status = 16 for this gateway.
    // Without this second check the caller would attempt an activation
    // sequence with no matching request, leading to spurious DB updates.
    memset(query_buffer, 0, sizeof(query_buffer));

    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT COUNT(*) "
             "FROM dlms_meter_fuota_upload "
             "WHERE gateway_id = '%s' "
             "AND upload_status = 16 "
             "LIMIT 1;",
             gateway_id.c_str());

    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("(%s) -> ❌ dlms_meter_fuota_upload query failed\n", gateway_id.c_str());
        fuota_status_flag = 0; // reset flag to prevent future false positives until next FUOTA request
        this->print_and_log("(%s) -> ✅ fuota_status_flag = %d\n",
                            gateway_id.c_str(), fuota_status_flag);
        return FAILURE;
    }

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        if (!this->mysql)
        {
            this->print_and_log("(%s) -> ❌ MySQL handle null before store_result (upload_status check)\n",
                                gateway_id.c_str());
            fuota_status_flag = 0; // reset flag to prevent future false positives until next FUOTA request
            this->print_and_log("(%s) -> ✅ fuota_status_flag = %d\n",
                                gateway_id.c_str(), fuota_status_flag);
            return FAILURE;
        }
        result = mysql_store_result(this->mysql);
    }

    if (result == nullptr)
    {
        this->print_and_log("(%s) -> ❌ mysql_store_result returned NULL (upload_status check)\n",
                            gateway_id.c_str());
        fuota_status_flag = 0; // reset flag to prevent future false positives until next FUOTA request
        this->print_and_log("(%s) -> ✅ fuota_status_flag = %d\n",
                            gateway_id.c_str(), fuota_status_flag);
        return FAILURE;
    }

    row = mysql_fetch_row(result);

    if (row == nullptr || row[0] == nullptr)
    {
        this->print_and_log("(%s) -> ❌ Failed to fetch COUNT from dlms_meter_fuota_upload\n",
                            gateway_id.c_str());
        fuota_status_flag = 0; // reset flag to prevent future false positives until next FUOTA request
        this->print_and_log("(%s) -> ✅ fuota_status_flag = %d\n",
                            gateway_id.c_str(), fuota_status_flag);
        mysql_free_result(result);
        return FAILURE;
    }

    int pending_count = atoi(row[0]);
    mysql_free_result(result);
    result = nullptr;

    if (pending_count == 0)
    {
        this->print_and_log("(%s) -> ⚠️ No upload_status=16 row found in dlms_meter_fuota_upload — skipping activation\n",
                            gateway_id.c_str());
        fuota_status_flag = 0; // reset flag to prevent future false positives until next FUOTA request
        this->print_and_log("(%s) -> ✅ fuota_status_flag = %d\n",
                            gateway_id.c_str(), fuota_status_flag);
        return FAILURE;
    }

    this->print_and_log("(%s) -> ✅ upload_status=16 confirmed (%d row(s)) — proceeding with activation\n",
                        gateway_id.c_str(), pending_count);

    return SUCCESS;
}

bool MySqlDatabase::fetch_latest_dlms_all_tamper(
    const char *meter_mac_address,
    char *gateway_id, Client &client)
{

    char query_buffer[1024] = {0};

    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT voltage_current_record, current_current_record, power_current_record, "
             "transaction_current_record, non_roll_over_current_record, other_current_record , "
             "control_current_record "
             "FROM dlms_all_tamper "
             "WHERE meter_mac_address = '%s' AND request_id = '0' AND gateway_id = '%s' "
             "ORDER BY last_download_time DESC LIMIT 1;",
             meter_mac_address, gateway_id);

    if (this->execute_query(query_buffer) == FAILURE)
        return false;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row)
    {
        mysql_free_result(res);
        return false;
    }

    client.current_record_count[0] = row[0] ? static_cast<uint8_t>(std::stoi(row[0])) : 0;
    client.current_record_count[1] = row[1] ? static_cast<uint8_t>(std::stoi(row[1])) : 0;
    client.current_record_count[2] = row[2] ? static_cast<uint8_t>(std::stoi(row[2])) : 0;
    client.current_record_count[3] = row[3] ? static_cast<uint8_t>(std::stoi(row[3])) : 0;
    client.current_record_count[4] = row[4] ? static_cast<uint8_t>(std::stoi(row[4])) : 0;
    client.current_record_count[5] = row[5] ? static_cast<uint8_t>(std::stoi(row[5])) : 0;
    client.current_record_count[6] = row[6] ? static_cast<uint8_t>(std::stoi(row[6])) : 0;

    mysql_free_result(res);
    return true;
}

int MySqlDatabase::count_rows_for_profile(
    char *table_name,
    char *meter_mac_address,
    char *gateway_id)
{
    char query_buffer[1024] = {0};

    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT COUNT(*) FROM %s WHERE meter_mac_address = '%s' AND request_id = '0' AND gateway_id = '%s';",
             table_name, meter_mac_address, gateway_id);

    if (this->execute_query(query_buffer) == FAILURE)
        return 0;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return 0;

    MYSQL_ROW row = mysql_fetch_row(res);
    uint8_t count = 0;

    if (row && row[0])
        count = static_cast<uint16_t>(std::stoi(row[0]));

    mysql_free_result(res);
    return count;
}

int MySqlDatabase::check_fuota_status_flag(const std::string &gateway_id)
{
    char query_buffer[512] = {0};
    MYSQL_RES *result = nullptr;
    MYSQL_ROW row;

    this->print_and_log("(%s) -> check_fuota_status_flag Start\n", gateway_id.c_str());

    snprintf(query_buffer, sizeof(query_buffer),
             "SELECT fuota_status_flag FROM odm_fuota_status_flag "
             "WHERE gateway_id = '%s' LIMIT 1;",
             gateway_id.c_str());

    if (this->execute_query(query_buffer) == FAILURE)
    {
        this->print_and_log("(%s) -> ❌ Query execution failed\n", gateway_id.c_str());
        return FAILURE;
    }

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);
        result = mysql_store_result(this->mysql);
    }

    if (result == nullptr)
    {
        this->print_and_log("(%s) -> ❌ mysql_store_result returned NULL\n", gateway_id.c_str());
        return FAILURE;
    }

    if (mysql_num_rows(result) == 0)
    {
        this->print_and_log("(%s) -> ⚠️ No entry found in odm_fuota_status_flag\n", gateway_id.c_str());
        mysql_free_result(result);
        return SUCCESS; // treat as no flag set
    }

    row = mysql_fetch_row(result);

    if (row == nullptr || row[0] == nullptr)
    {
        this->print_and_log("(%s) -> ❌ Failed to fetch fuota_status_flag\n", gateway_id.c_str());
        mysql_free_result(result);
        return FAILURE;
    }

    int fuota_flag = atoi(row[0]);

    mysql_free_result(result);

    this->print_and_log("(%s) -> fuota_status_flag = %d\n", gateway_id.c_str(), fuota_flag);

    if (fuota_flag == 1)
    {
        this->print_and_log("(%s) -> 🚫 FUOTA already in progress\n", gateway_id.c_str());
        return FAILURE;
    }

    return SUCCESS;
}

/*
 * load_cycle_config_from_db() 30/04/26
 *
 * Reads one row from gateway_cycle_config for the given gateway_id and
 * populates cfg.  Returns true on success, false if the row is missing or
 * the query fails (caller should fall back to config.json values).
 *
 * Thread-safe: uses the existing mysql_mutex and MysqlThreadGuard pattern
 * already established throughout database.cpp.
 */
bool MySqlDatabase::load_cycle_config_from_db(const char *gateway_id,
                                              CycleConfig &cfg, Client &client)
{
    MysqlThreadGuard guard;

    // ── Build query ──────────────────────────────────────────────────────────
    char query[512];
    snprintf(query, sizeof(query),
             "SELECT "
             "  hes_cycle_activity_enable, "
             "  ip_pull_every_n_cycles, "
             "  bhl_pull_every_n_cycles, "
             "  dlp_pull_every_n_cycles, "
             "  blp_pull_every_n_cycles, "
             "  tamper_pull_every_n_cycles, "
             "  scaler_pull_every_n_cycles, "
             "  ifv_pull_every_n_cycles, "
             "  nameplate_pull_every_n_cycles, "
             "  pull_order "
             "FROM gateway_cycle_config "
             "WHERE gateway_id = '%s' "
             "LIMIT 1",
             gateway_id);

    // ── Execute query ────────────────────────────────────────────────────────
    MYSQL_RES *result = nullptr;
    MYSQL_ROW row;

    {
        std::lock_guard<std::mutex> lock(this->mysql_mutex);

        if (!this->mysql)
        {
            this->print_and_log(
                "[load_cycle_config_from_db] MySQL not connected "
                "(gateway %s)\n",
                gateway_id);
            return false;
        }

        // Attempt reconnect if the connection went away
        if (mysql_ping(this->mysql) != 0)
        {
            this->print_and_log(
                "[load_cycle_config_from_db] MySQL connection lost – "
                "reconnecting\n");
            // connect_to_mysql() acquires mysql_mutex internally, so call
            // without the lock held.  Drop lock, reconnect, re-acquire.
        }

        if (mysql_query(this->mysql, query) != 0)
        {
            this->print_and_log(
                "[load_cycle_config_from_db] Query error for gateway %s: %s\n",
                gateway_id, mysql_error(this->mysql));
            return false;
        }

        result = mysql_store_result(this->mysql);
    }

    if (!result)
    {
        this->print_and_log(
            "[load_cycle_config_from_db] mysql_store_result failed "
            "(gateway %s)\n",
            gateway_id);
        return false;
    }

    row = mysql_fetch_row(result);

    if (!row)
    {
        // No row → gateway not registered in the config table yet
        this->print_and_log(
            "[load_cycle_config_from_db] No config row found for gateway "
            "%s – will use config.json defaults\n",
            gateway_id);
        mysql_free_result(result);
        return false;
    }

    // ── Parse columns ────────────────────────────────────────────────────────
    //  Column order matches the SELECT list above (indices 0-10).
    auto safe_u8 = [](const char *v, uint8_t def) -> uint8_t {
        return (v && *v) ? static_cast<uint8_t>(std::atoi(v)) : def;
    };

    cfg.hes_cycle_activity_enable = safe_u8(row[0], 1);
    cfg.ip_pull_every_n_cycles = safe_u8(row[1], 1);
    cfg.bhl_pull_every_n_cycles = safe_u8(row[2], 1);
    cfg.dlp_pull_every_n_cycles = safe_u8(row[3], 1);
    cfg.blp_pull_every_n_cycles = safe_u8(row[4], 1);
    cfg.tamper_pull_every_n_cycles = safe_u8(row[5], 1);
    cfg.scaler_pull_every_n_cycles = safe_u8(row[6], 0);
    cfg.ifv_pull_every_n_cycles = safe_u8(row[7], 1);
    cfg.nameplate_pull_every_n_cycles = safe_u8(row[8], 1);
    cfg.pull_order_str = row[9] ? std::string(row[9]) : "IP,DLP,BLP,BHP,TP,IFV,NP,SP";

    cfg.loaded_from_db = true;

    mysql_free_result(result);

    this->print_and_log(
        "[load_cycle_config_from_db] Loaded config for gateway %s: "
        "cycle=%d ip=%d bhl=%d dlp=%d blp=%d tamper=%d "
        "scaler=%d ifv=%d nameplate=%d\n",
        gateway_id,
        cfg.hes_cycle_activity_enable,
        cfg.ip_pull_every_n_cycles,
        cfg.bhl_pull_every_n_cycles,
        cfg.dlp_pull_every_n_cycles,
        cfg.blp_pull_every_n_cycles,
        cfg.tamper_pull_every_n_cycles,
        cfg.scaler_pull_every_n_cycles,
        cfg.ifv_pull_every_n_cycles,
        cfg.nameplate_pull_every_n_cycles);

    return true;
}

int MySqlDatabase::load_cycle_counters_from_db(const char *gateway_id, CycleConfig &cfg)
{
    char query[256];
    snprintf(query, sizeof(query),
             "SELECT ip_cycle_counter, bhl_cycle_counter, dlp_cycle_counter, "
             "blp_cycle_counter, tamper_cycle_counter, scaler_cycle_counter, "
             "ifv_cycle_counter, nameplate_cycle_counter "
             "FROM gateway_cycle_counters WHERE gateway_id = '%s'",
             gateway_id);

    if (this->execute_query(query) == FAILURE)
        return FAILURE;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return FAILURE;

    MYSQL_ROW row = mysql_fetch_row(res);
    if (row)
    {
        this->print_and_log("[load_cycle_counters_from_db] \n");
        cfg.ip_cycle_counter = row[0] ? atoi(row[0]) : 0;
        cfg.bhl_cycle_counter = row[1] ? atoi(row[1]) : 0;
        cfg.dlp_cycle_counter = row[2] ? atoi(row[2]) : 0;
        cfg.blp_cycle_counter = row[3] ? atoi(row[3]) : 0;
        cfg.tamper_cycle_counter = row[4] ? atoi(row[4]) : 0;
        cfg.scaler_cycle_counter = row[5] ? atoi(row[5]) : 0;
        cfg.ifv_cycle_counter = row[6] ? atoi(row[6]) : 0;
        cfg.nameplate_cycle_counter = row[7] ? atoi(row[7]) : 0;
        mysql_free_result(res);
        return SUCCESS;
    }

    // No row exists – insert default counters
    mysql_free_result(res); // free once
    snprintf(query, sizeof(query),
             "INSERT INTO gateway_cycle_counters (gateway_id) VALUES ('%s')",
             gateway_id);
    if (this->execute_query(query) == FAILURE)
        return FAILURE;

    // Set defaults in config
    cfg.ip_cycle_counter = cfg.bhl_cycle_counter = cfg.dlp_cycle_counter = 0;
    cfg.blp_cycle_counter = cfg.tamper_cycle_counter = cfg.scaler_cycle_counter = 0;
    cfg.ifv_cycle_counter = cfg.nameplate_cycle_counter = 0;

    return SUCCESS;
}

int MySqlDatabase::save_cycle_counters_to_db(const char *gateway_id, const CycleConfig &cfg)
{
    char query[1024];
    snprintf(query, sizeof(query),
             "INSERT INTO gateway_cycle_counters (gateway_id, ip_cycle_counter, bhl_cycle_counter, "
             "dlp_cycle_counter, blp_cycle_counter, tamper_cycle_counter, scaler_cycle_counter, "
             "ifv_cycle_counter, nameplate_cycle_counter) "
             "VALUES ('%s', %d, %d, %d, %d, %d, %d, %d, %d) "
             "ON DUPLICATE KEY UPDATE "
             "ip_cycle_counter = VALUES(ip_cycle_counter), "
             "bhl_cycle_counter = VALUES(bhl_cycle_counter), "
             "dlp_cycle_counter = VALUES(dlp_cycle_counter), "
             "blp_cycle_counter = VALUES(blp_cycle_counter), "
             "tamper_cycle_counter = VALUES(tamper_cycle_counter), "
             "scaler_cycle_counter = VALUES(scaler_cycle_counter), "
             "ifv_cycle_counter = VALUES(ifv_cycle_counter), "
             "nameplate_cycle_counter = VALUES(nameplate_cycle_counter)",
             gateway_id,
             cfg.ip_cycle_counter, cfg.bhl_cycle_counter, cfg.dlp_cycle_counter,
             cfg.blp_cycle_counter, cfg.tamper_cycle_counter, cfg.scaler_cycle_counter,
             cfg.ifv_cycle_counter, cfg.nameplate_cycle_counter);

    return this->execute_query(query);
}

// Function to get dlms_parameter_config value from meter_details table
// dlms_parameter_config is a 2-byte integer (uint16_t)

uint16_t MySqlDatabase::get_dlms_parameter_config(std::string meter_address)
{
    char query[256];

    snprintf(query,
             sizeof(query),
             "SELECT dlms_parameter_config "
             "FROM meter_details "
             "WHERE meter_address = '%s' "
             "LIMIT 1",
             meter_address.c_str());

    if (this->execute_query(query) == FAILURE)
        return 0;

    MYSQL_RES *res = mysql_store_result(this->mysql);

    if (!res)
        return 0;

    MYSQL_ROW row = mysql_fetch_row(res);

    uint16_t dlms_parameter_config = 0;

    if (row)
    {
        this->print_and_log(
            "[%s] dlms_parameter_config found for meter %s\n",
            __FUNCTION__,
            meter_address.c_str());

        dlms_parameter_config = row[0] ? static_cast<uint16_t>(atoi(row[0])) : 0;
    }
    else
    {
        this->print_and_log(
            "[%s] No dlms_parameter_config found for meter %s\n",
            __FUNCTION__,
            meter_address.c_str());
    }

    mysql_free_result(res);

    return dlms_parameter_config;
}
bool MySqlDatabase::is_billing_metadata_available(const char *meter_mac_address,
                                                  const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    if (!meter_mac_address || !gateway_id)
    {
        this->print_and_log("%s: null parameter\n", __FUNCTION__);
        return false;
    }

    char query_buf[512] = {0};

    snprintf(query_buf, sizeof(query_buf),
             "SELECT CASE WHEN COUNT(*) > 0 THEN 1 ELSE 0 END AS result "
             "FROM dlms_billing_metadata "
             "WHERE meter_mac_address = '%s' "
             "  AND gateway_id        = '%s';",
             meter_mac_address,
             gateway_id);

    if (this->execute_query(query_buf) != 0)
    {
        this->print_and_log("%s: query failed for mac=%s\n",
                            __FUNCTION__, meter_mac_address);
        return false;
    }

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
    {
        this->print_and_log("%s: mysql_store_result failed\n", __FUNCTION__);
        return false;
    }

    MYSQL_ROW row = mysql_fetch_row(res);
    bool available = false;

    if (row && row[0])
        available = (std::stoi(row[0]) == 1);

    mysql_free_result(res);

    this->print_and_log("%s: billing metadata available for mac=%s gw=%s: %s\n",
                        __FUNCTION__, meter_mac_address, gateway_id,
                        available ? "TRUE" : "FALSE");

    return available;
}
int MySqlDatabase::fetch_billing_current_entries(const char *meter_mac_address,
                                                 const char *gateway_id,
                                                 uint32_t &out_current_entries)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    if (!meter_mac_address || !gateway_id)
    {
        this->print_and_log("%s: null parameter\n", __FUNCTION__);
        return FAILURE;
    }

    char query_buf[512] = {0};

    snprintf(query_buf, sizeof(query_buf),
             "SELECT current_entries "
             "FROM dlms_billing_metadata "
             "WHERE meter_mac_address = '%s' "
             "AND gateway_id = '%s' "
             "LIMIT 1;",
             meter_mac_address,
             gateway_id);

    if (this->execute_query(query_buf) != 0)
    {
        this->print_and_log("%s: query failed for mac=%s\n",
                            __FUNCTION__, meter_mac_address);
        return FAILURE;
    }

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
    {
        this->print_and_log("%s: mysql_store_result failed\n", __FUNCTION__);
        return FAILURE;
    }

    MYSQL_ROW row = mysql_fetch_row(res);

    // ── No row found — meter not in billing metadata table ────────────────
    if (!row)
    {
        this->print_and_log("%s: no billing metadata row for mac=%s\n",
                            __FUNCTION__, meter_mac_address);
        mysql_free_result(res);
        return FAILURE;
    }

    // ── Row found but current_entries is NULL ─────────────────────────────
    if (!row[0])
    {
        this->print_and_log("%s: current_entries is NULL for mac=%s\n",
                            __FUNCTION__, meter_mac_address);
        mysql_free_result(res);
        return FAILURE;
    }

    uint32_t current_entries = static_cast<uint32_t>(atoi(row[0]));
    mysql_free_result(res);

    // ── No records in meter — caller should return null packet ────────────
    if (current_entries == 0)
    {
        this->print_and_log("%s: current_entries = 0 for mac=%s — no records\n",
                            __FUNCTION__, meter_mac_address);
        return FAILURE;
    }

    out_current_entries = current_entries;

    this->print_and_log("%s: current_entries = %u for mac=%s\n",
                        __FUNCTION__, current_entries, meter_mac_address);
    return SUCCESS;
}

//==============================added by Amith KN 07/07/26===============================================//
int MySqlDatabase::get_meter_fuota_status(int request_id, int &status)
{
    char query[128];
    snprintf(query, sizeof(query),
             "SELECT upload_status FROM dlms_meter_fuota_upload WHERE request_id = %d",
             request_id);
    if (execute_query(query) != SUCCESS)
        return FAILURE;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return FAILURE;
    MYSQL_ROW row = mysql_fetch_row(res);
    if (row && row[0])
    {
        status = atoi(row[0]);
        mysql_free_result(res);
        return SUCCESS;
    }
    mysql_free_result(res);
    return FAILURE;
}

bool MySqlDatabase::get_fuota_upload_request_state(unsigned int req_id, int &upload_status, int &error_code, int &no_of_attempts)
{
    char query[256];
    snprintf(query, sizeof(query),
             "SELECT upload_status, error_code, no_of_attempts FROM dlms_fuota_upload WHERE request_id = %u",
             req_id);
    if (execute_query(query) != SUCCESS)
        return false;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return false;

    MYSQL_ROW row = mysql_fetch_row(res);
    if (row && row[0] && row[1] && row[2])
    {
        upload_status = atoi(row[0]);
        error_code = atoi(row[1]);
        no_of_attempts = atoi(row[2]);
        mysql_free_result(res);
        return true;
    }

    mysql_free_result(res);
    return false;
}

std::vector<std::pair<std::string, int>> MySqlDatabase::get_silenced_nodes_from_db(const char *gateway_id)
{
    std::vector<std::pair<std::string, int>> nodes;

    char query_buf[512] = {0};

    snprintf(query_buf, sizeof(query_buf),
             "SELECT meter_mac_address, hop_count "
             "FROM unsilenced_nodes_for_fuota "
             "WHERE gateway_id = '%s' AND Fuota_status = 1;",
             gateway_id);

    if (execute_query(query_buf) != SUCCESS)
        return nodes;

    MYSQL_RES *result = mysql_store_result(this->mysql);
    if (!result)
    {
        print_and_log("[DB ERROR] get_silenced_nodes_from_db failed for gateway [%s]\n",
                      gateway_id);
        return nodes;
    }

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result)) != nullptr)
    {
        unsigned long *lengths = mysql_fetch_lengths(result);

        std::string short_mac = short_mac_from_blob(
            reinterpret_cast<const unsigned char *>(row[0]),
            static_cast<int>(lengths[0]));

        if (!short_mac.empty())
        {
            int hop_count = row[1] ? std::stoi(row[1]) : 0;
            nodes.emplace_back(std::move(short_mac), hop_count);
        }
    }

    mysql_free_result(result);
    return nodes;
}

// Extracts the last 4 bytes of an 8-byte MAC BLOB and returns them as
// an uppercase hex string (e.g. "AABB1122"). Returns "" on bad input.
std::string MySqlDatabase::short_mac_from_blob(const unsigned char *blob, int len)
{
    static constexpr int FULL_MAC_BLOB_LEN = 8;
    static constexpr int SHORT_MAC_OFFSET = 4; // bytes 4–7 form the short MAC

    if (!blob || len != FULL_MAC_BLOB_LEN)
        return {};

    char hex[9];
    snprintf(hex, sizeof(hex), "%02X%02X%02X%02X",
             blob[SHORT_MAC_OFFSET],
             blob[SHORT_MAC_OFFSET + 1],
             blob[SHORT_MAC_OFFSET + 2],
             blob[SHORT_MAC_OFFSET + 3]);
    return hex;
}

// -----------------------------------------------------------------------------
// JSON escaping / unescaping (safe for strings that may contain ", \, /, etc.)
// -----------------------------------------------------------------------------
static std::string json_escape(const std::string &s)
{
    std::ostringstream oss;
    for (char c : s)
    {
        switch (c)
        {
            case '"':
                oss << "\\\"";
                break;
            case '\\':
                oss << "\\\\";
                break;
            case '/':
                oss << "\\/";
                break;
            case '\b':
                oss << "\\b";
                break;
            case '\f':
                oss << "\\f";
                break;
            case '\n':
                oss << "\\n";
                break;
            case '\r':
                oss << "\\r";
                break;
            case '\t':
                oss << "\\t";
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    oss << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                        << static_cast<int>(c);
                }
                else
                {
                    oss << c;
                }
                break;
        }
    }
    return oss.str();
}

static std::string json_unescape(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '\\' && i + 1 < s.size())
        {
            char c = s[i + 1];
            switch (c)
            {
                case '"':
                    out.push_back('"');
                    break;
                case '\\':
                    out.push_back('\\');
                    break;
                case '/':
                    out.push_back('/');
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                default:
                    out.push_back(c);
                    break; // fallback
            }
            ++i;
        }
        else
        {
            out.push_back(s[i]);
        }
    }
    return out;
}

static std::string bytes_to_hex(const uint8_t *buf, size_t len)
{
    std::string out;
    out.reserve(len * 2);
    char h[3];
    for (size_t i = 0; i < len; ++i)
    {
        snprintf(h, sizeof(h), "%02X", buf[i]);
        out += h;
    }
    return out;
}

static void hex_to_bytes(const std::string &hex, uint8_t *buf, size_t buflen)
{
    memset(buf, 0, buflen);
    for (size_t i = 0; i + 1 < hex.size() && (i / 2) < buflen; i += 2)
    {
        unsigned int b = 0;
        if (sscanf(hex.c_str() + i, "%2x", &b) == 1)
            buf[i / 2] = static_cast<uint8_t>(b);
    }
}

static void append_activation_array(std::ostringstream &oss,
                                    const std::vector<sc::ActivationItemSnapshot> &items)
{
    oss << "[";
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (i)
            oss << ",";
        oss << "{\"request_id\":" << items[i].request_id
            << ",\"scheduled_epoch_ms\":" << items[i].scheduled_epoch_ms << "}";
    }
    oss << "]";
}

static void parse_activation_array(const std::string &body,
                                   std::vector<sc::ActivationItemSnapshot> &out)
{
    out.clear();
    std::regex item_re("\\{\\s*\"request_id\"\\s*:\\s*(-?\\d+)\\s*,\\s*"
                       "\"scheduled_epoch_ms\"\\s*:\\s*(-?\\d+)\\s*\\}");
    for (std::sregex_iterator it(body.begin(), body.end(), item_re), end; it != end; ++it)
    {
        sc::ActivationItemSnapshot a;
        try
        {
            a.request_id = std::stoi((*it)[1].str());
            a.scheduled_epoch_ms = std::stoll((*it)[2].str());
            out.push_back(a);
        }
        catch (...)
        { /* skip malformed item */
        }
    }
}

// -----------------------------------------------------------------------------
// Serialize / parse sc::QueuedRequestSnapshot arrays
// (separate from append_activation_array/parse_activation_array because this
// snapshot carries a string field, not just request_id + epoch_ms)
// -----------------------------------------------------------------------------
static void append_queued_requests_array(std::ostringstream &oss,
                                         const std::vector<sc::QueuedRequestSnapshot> &items)
{
    oss << "[";
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (i)
            oss << ",";
        oss << "{\"request_id\":" << items[i].request_id
            << ",\"cmd_hex\":\"" << json_escape(items[i].cmd_hex) << "\"}";
    }
    oss << "]";
}

static void parse_queued_requests_array(const std::string &arr_body,
                                        std::vector<sc::QueuedRequestSnapshot> &items)
{
    items.clear();
    std::regex item_re("\\{[^}]*\\}");
    auto begin = std::sregex_iterator(arr_body.begin(), arr_body.end(), item_re);
    auto end = std::sregex_iterator();
    for (auto it = begin; it != end; ++it)
    {
        const std::string obj = it->str();

        std::regex id_re("\"request_id\"\\s*:\\s*(-?[0-9]+)");
        std::regex hex_re("\"cmd_hex\"\\s*:\\s*\"((?:[^\"\\\\]|\\\\.)*)\"");
        std::smatch m;

        sc::QueuedRequestSnapshot q;
        q.request_id = -1;
        if (std::regex_search(obj, m, id_re) && m.size() > 1)
        {
            try
            {
                q.request_id = std::stoi(m[1].str());
            }
            catch (...)
            {
                q.request_id = -1;
            }
        }
        if (std::regex_search(obj, m, hex_re) && m.size() > 1)
            q.cmd_hex = json_unescape(m[1].str());

        items.push_back(q);
    }
}

// -----------------------------------------------------------------------------
// Build JSON from SessionCheckpoint
// -----------------------------------------------------------------------------
static std::string build_checkpoint_json(const sc::SessionCheckpoint &cp)
{
    std::ostringstream oss;
    oss << "{";
    oss << "\"schema_version\":" << cp.schema_version << ",";
    oss << "\"gateway_id\":\"" << json_escape(cp.gateway_id) << "\",";
    oss << "\"saved_epoch_ms\":" << cp.saved_epoch_ms << ",";
    oss << "\"fuota_active\":" << (cp.fuota_active ? "true" : "false") << ",";

    // FuotaCheckpoint — Meter FUOTA only, kept FLAT (parser can't handle nesting)
    oss << "\"fuota\":{";
    oss << "\"meter_active\":" << (cp.fuota.meter_active ? "true" : "false") << ",";
    oss << "\"meter_request_id\":" << cp.fuota.meter_request_id << ",";
    oss << "\"meter_state\":" << cp.fuota.meter_state << ",";
    oss << "\"meter_hop_count\":" << cp.fuota.meter_hop_count << ",";
    oss << "\"meter_target_mac\":\"" << json_escape(cp.fuota.meter_target_mac) << "\",";
    oss << "\"pan_source_addr\":\"" << json_escape(cp.fuota.pan_source_addr) << "\",";
    oss << "\"route_string\":\"" << json_escape(cp.fuota.route_string) << "\",";
    oss << "\"firmware_path\":\"" << json_escape(cp.fuota.firmware_path) << "\",";
    oss << "\"key_command_hex\":\"" << json_escape(cp.fuota.key_command_hex) << "\",";
    oss << "\"key_command_len\":" << cp.fuota.key_command_len << ",";
    oss << "\"firmware_size\":" << cp.fuota.firmware_size << ",";
    oss << "\"sector_value\":" << cp.fuota.sector_value << ",";
    oss << "\"base_hdr_len\":" << cp.fuota.base_hdr_len << ",";
    oss << "\"max_sub_page_count\":" << cp.fuota.max_sub_page_count << ",";
    oss << "\"current_page\":" << cp.fuota.current_page << ",";
    oss << "\"current_subpage\":" << cp.fuota.current_subpage << ",";
    oss << "\"total_pages\":" << cp.fuota.total_pages << ",";
    oss << "\"total_subpages\":" << cp.fuota.total_subpages;
    oss << "},";

    // Meter pending activations — TOP LEVEL, because the "fuota" regex
    // stops at the first '}' and would truncate a nested array.
    oss << "\"meter_pending_activations\":";
    append_activation_array(oss, cp.fuota.pending_activations);
    oss << ",";

    // Activation queue
    oss << "\"activation_queue\":";
    append_activation_array(oss, cp.activation_queue);
    oss << ",";

    // Not-yet-started requests still in Meter_FUOTA at snapshot time — TOP
    // LEVEL for the same reason as the two arrays above.
    oss << "\"queued_requests\":";
    append_queued_requests_array(oss, cp.queued_requests);
    oss << ",";

    oss << "\"stale_window_ms\":" << cp.stale_window_ms;
    oss << "}";
    return oss.str();
}

static bool parse_checkpoint_json(const std::string &json, sc::SessionCheckpoint &cp)
{
    try
    {
        auto extract_string = [](const std::string &body, const std::string &key) -> std::string {
            std::regex re("\"" + key + "\"\\s*:\\s*\"((?:[^\"\\\\]|\\\\.)*)\"");
            std::smatch m;
            if (std::regex_search(body, m, re) && m.size() > 1)
                return json_unescape(m[1].str());
            return "";
        };
        auto extract_number = [](const std::string &body, const std::string &key) -> long long {
            std::regex re("\"" + key + "\"\\s*:\\s*(-?[0-9]+)");
            std::smatch m;
            if (std::regex_search(body, m, re) && m.size() > 1)
            {
                try
                {
                    return std::stoll(m[1].str());
                }
                catch (...)
                {
                    return 0;
                }
            }
            return 0;
        };
        auto extract_bool = [](const std::string &body, const std::string &key) -> bool {
            std::regex re("\"" + key + "\"\\s*:\\s*(true|false)");
            std::smatch m;
            if (std::regex_search(body, m, re) && m.size() > 1)
                return m[1].str() == "true";
            return false;
        };

        int schema = static_cast<int>(extract_number(json, "schema_version"));
        if (schema != CURRENT_SCHEMA_VERSION)
        {
            return false;
        }
        cp.schema_version = schema;

        std::string gid = extract_string(json, "gateway_id");
        strncpy(cp.gateway_id, gid.c_str(), sizeof(cp.gateway_id) - 1);
        cp.gateway_id[sizeof(cp.gateway_id) - 1] = '\0';

        cp.saved_epoch_ms = extract_number(json, "saved_epoch_ms");
        cp.fuota_active = extract_bool(json, "fuota_active");
        cp.stale_window_ms = extract_number(json, "stale_window_ms");

        // ---- "fuota" object (flat — no nested {} or [] inside it) ----
        std::regex fuota_re("\"fuota\"\\s*:\\s*\\{([^}]*)\\}");
        std::smatch fuota_match;
        if (std::regex_search(json, fuota_match, fuota_re) && fuota_match.size() > 1)
        {
            const std::string fuota_body = fuota_match[1].str();

            auto fv = [&](const std::string &key) { return extract_string(fuota_body, key); };
            auto fn = [&](const std::string &key) { return extract_number(fuota_body, key); };
            auto fb = [&](const std::string &key) { return extract_bool(fuota_body, key); };

            cp.fuota.meter_active = fb("meter_active");
            cp.fuota.meter_request_id = static_cast<int>(fn("meter_request_id"));
            cp.fuota.meter_state = static_cast<int>(fn("meter_state"));
            cp.fuota.meter_hop_count = static_cast<int>(fn("meter_hop_count"));
            cp.fuota.meter_target_mac = fv("meter_target_mac");
            cp.fuota.pan_source_addr = fv("pan_source_addr");
            cp.fuota.route_string = fv("route_string");
            cp.fuota.firmware_path = fv("firmware_path");
            cp.fuota.key_command_hex = fv("key_command_hex");
            cp.fuota.key_command_len = static_cast<int>(fn("key_command_len"));
            cp.fuota.firmware_size = fn("firmware_size");
            cp.fuota.sector_value = static_cast<int>(fn("sector_value"));
            cp.fuota.base_hdr_len = static_cast<int>(fn("base_hdr_len"));
            cp.fuota.max_sub_page_count = static_cast<int>(fn("max_sub_page_count"));
            cp.fuota.current_page = static_cast<int>(fn("current_page"));
            cp.fuota.current_subpage = static_cast<int>(fn("current_subpage"));
            cp.fuota.total_pages = static_cast<int>(fn("total_pages"));
            cp.fuota.total_subpages = static_cast<int>(fn("total_subpages"));
        }
        else
        {
            cp.fuota = sc::FuotaCheckpoint{};
        }

        {
            std::regex arr_re("\"meter_pending_activations\"\\s*:\\s*\\[([^\\]]*)\\]");
            std::smatch m;
            if (std::regex_search(json, m, arr_re) && m.size() > 1)
                parse_activation_array(m[1].str(), cp.fuota.pending_activations);
            else
                cp.fuota.pending_activations.clear();
        }

        {
            std::regex arr_re("\"activation_queue\"\\s*:\\s*\\[([^\\]]*)\\]");
            std::smatch m;
            if (std::regex_search(json, m, arr_re) && m.size() > 1)
                parse_activation_array(m[1].str(), cp.activation_queue);
            else
                cp.activation_queue.clear();
        }

        {
            std::regex arr_re("\"queued_requests\"\\s*:\\s*\\[([^\\]]*)\\]");
            std::smatch m;
            if (std::regex_search(json, m, arr_re) && m.size() > 1)
                parse_queued_requests_array(m[1].str(), cp.queued_requests);
            else
                cp.queued_requests.clear();
        }

        return true;
    }
    catch (const std::exception &)
    {
        return false;
    }
}

// -----------------------------------------------------------------------------
// Save / Load / Clear
// -----------------------------------------------------------------------------

// Portable directory creation fallback (no std::filesystem) — mirrors the
// lambda used in Client::create_gateway_log_file() so both logs and
// checkpoints follow the same "base_folder/gateway_id/..." layout.
static bool create_directories_fallback(const std::string &path,
                                        std::error_code &ec)
{
    ec.clear();
    if (path.empty())
    {
        ec = std::make_error_code(std::errc::invalid_argument);
        return false;
    }
    std::string accum;
    size_t pos = 0;
    if (path[0] == '/')
    {
        accum = "/";
        pos = 1;
    }
    while (pos <= path.size())
    {
        size_t next = path.find('/', pos);
        std::string part = path.substr(
            pos, (next == std::string::npos) ? std::string::npos : next - pos);
        if (!part.empty())
        {
            if (!accum.empty() && accum.back() != '/')
                accum += "/";
            accum += part;
            struct stat st;
            if (stat(accum.c_str(), &st) != 0)
            {
                if (mkdir(accum.c_str(), 0755) != 0)
                {
                    ec = std::error_code(errno, std::generic_category());
                    return false;
                }
            }
            else
            {
                if (!S_ISDIR(st.st_mode))
                {
                    ec = std::make_error_code(std::errc::not_a_directory);
                    return false;
                }
            }
        }
        if (next == std::string::npos)
            break;
        pos = next + 1;
    }
    return true;
}

// Base folder for session checkpoints, one subfolder per gateway:
//   Session_Checkpoints/<gateway_id>/checkpoint.json
// Kept in a helper so save/load/clear can never drift apart on the path.
static std::string gateway_checkpoint_path(const char *gateway_id)
{
    static const std::string base_folder = "Session_Checkpoints";
    std::string gw_folder = base_folder + "/" + gateway_id;
    return gw_folder + "/checkpoint.json";
}

int MySqlDatabase::save_gateway_session(const char *gateway_id, const sc::SessionCheckpoint &cp)
{
    this->print_and_log("[save_gateway_session start]\n");
    if (!gateway_id || *gateway_id == '\0')
        return -1;

    std::string base_folder = "Session_Checkpoints";
    std::string gw_folder = base_folder + "/" + gateway_id;

    std::error_code ec;
    create_directories_fallback(gw_folder, ec);
    if (ec)
    {
        std::cout << "Failed to create directory: " << ec.message() << std::endl;
        return -1;
    }
    std::cout << "Directory created/exists: " << gw_folder << std::endl;

    std::string filename = gateway_checkpoint_path(gateway_id);
    std::string tmp = filename + ".tmp";

    std::ofstream ofs(tmp);
    if (!ofs)
        return -1;

    ofs << build_checkpoint_json(cp);
    ofs.close();

    if (std::rename(tmp.c_str(), filename.c_str()) != 0)
        return -1;

    std::cout << "Session checkpoint written: " << filename << std::endl;
    return 0;
}

int MySqlDatabase::load_gateway_session(const char *gateway_id, sc::SessionCheckpoint &cp)
{
    if (!gateway_id || *gateway_id == '\0')
        return -1;

    std::string filename = gateway_checkpoint_path(gateway_id);
    std::ifstream ifs(filename);
    if (!ifs)
        return 1; // not found

    std::string json((std::istreambuf_iterator<char>(ifs)),
                     std::istreambuf_iterator<char>());
    if (json.empty())
        return -1;

    if (!parse_checkpoint_json(json, cp))
        return -1;

    return 0;
}

int MySqlDatabase::clear_gateway_session(const char *gateway_id)
{
    this->print_and_log("Clearing session checkpoint for gateway: %s\n", gateway_id);
    if (!gateway_id || *gateway_id == '\0')
        return -1;

    std::string filename = gateway_checkpoint_path(gateway_id);
    return (std::remove(filename.c_str()) == 0) ? 0 : -1;
}

// added on 17/08/26 by Amith KN
int MySqlDatabase::has_dlms_parameter_config_7(const char *meter_address)
{
    if (meter_address == nullptr || meter_address[0] == '\0')
    {
        this->print_and_log("[DB] Invalid meter_address for DLMS config lookup\n");
        return false;
    }

    char query[512] = {0};

    snprintf(query, sizeof(query),
             "SELECT COUNT(1) "
             "FROM meter_details "
             "WHERE meter_address = '%s' "
             "AND dlms_parameter_config = 7;",
             meter_address);

    if (this->execute_query(query))
    {
        return FAILURE;
    }

    MYSQL_RES *result = mysql_store_result(this->mysql);
    if (!result)
    {
        this->print_and_log("MySQL store result failed\n");
        return FAILURE;
    }

    // There will be exactly one row; fetch it.
    MYSQL_ROW row = mysql_fetch_row(result);
    int count = 0;
    if (row && row[0])
    {
        count = atoi(row[0]); // convert the count string to integer
    }

    mysql_free_result(result);

    // Return SUCCESS only if the count is > 0.
    return (count > 0) ? SUCCESS : FAILURE;
}

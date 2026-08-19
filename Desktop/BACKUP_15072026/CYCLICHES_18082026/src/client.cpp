#include "../inc/client.h"
#include "../inc/String_functions.h"
#include "../inc/utility.h"
#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

static std::string obis_to_string(const unsigned char *obis);
Client::Client()
{
    std::cout << "Client constructor called" << std::endl;

    this->stateInfo.targetState = ClientTargetState::IDLE;
    this->stateInfo.timeoutState = ClientTimeoutState::TIMER_PGWID_RX;
    this->stateInfo.currentState = ClientCurrentState::IDLE;

    //==============================Added by LHK=====================//
    fuota = std::make_unique<Fuota>(*this);
    // print_and_log("Client ctor end, fuota=%p\n", fuota.get());
}

Client::~Client()
{
    std::cout << "Client destructor called" << std::endl;

    if (this->client_socket != -1)
    {
        shutdown(this->get_client_socket(), SHUT_RDWR);
        close(this->get_client_socket());
    }

    // (added by Amith KN 27/06/26) — always stop/join the activation timer
    // thread regardless of socket state. activation_timer_thread is a
    // std::thread member; if it's still joinable when this destructor
    // returns, its own destructor will call std::terminate(). Tying this
    // to the "socket was open" branch above was fragile, so it's now
    // unconditional (stop_activation_timer_thread() is itself a no-op if
    // the thread was never started).
    stop_activation_timer_thread();
}

void Client::set_client_socket(int client_socket)
{
    this->client_socket = client_socket;
}

int Client::get_client_socket(void) { return this->client_socket; }

bool Client::register_client(char *gateway_id, Client *new_client)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::array<char, 16> key;
    std::memcpy(key.data(), gateway_id, 16);

    std::lock_guard<std::mutex> lock(Server::clients_mutex);

    auto it = Server::g_clients.find(key);

    if (it != Server::g_clients.end())
    {
        this->print_and_log("Gateway already connected.\n");
        it->second->duplicate_gateway = true; // Client
        it->second->allow_reconnect = false;  // MQTT flag on-dissconnect
        Server::g_clients.erase(it);
    }

    Server::g_clients[key] = new_client;

    this->print_and_log("Total number of clients connected: %d\n", Server::g_clients.size());

    return true;
}

void Client::unregister_client(char *gateway_id, Client *current_client)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::array<char, 16> key;
    std::memcpy(key.data(), gateway_id, 16);

    std::lock_guard<std::mutex> lock(Server::clients_mutex);

    auto it = Server::g_clients.find(key);

    if (it != Server::g_clients.end())
    {
        if (it->second == current_client)
        {
            Server::g_clients.erase(it);
            this->print_and_log("Client removed correctly.\n");
            this->print_and_log("Update gateway_status_info\n");
            this->update_into_gateway_status_info((const uint8_t *)this->pgwid,
                                                  Status::DISCONNECTED, this->val1,
                                                  this->val2, this->val3);
            this->print_and_log("[❌GW_DISCONNECTED][%s]\n", this->gateway_id);
            this->update_dlms_mqtt_info(this->gateway_id, 0);
            if (this->client_socket != -1)
            {
                shutdown(this->client_socket, SHUT_RDWR);
                close(this->client_socket);
                this->client_socket = -1;
            }
        }
        else
        {
            this->print_and_log("Client not removed (pointer does not match).\n");
        }
    }
    else
    {
        this->print_and_log(
            "No client found to remove (may already be deleted).\n");
    }

    this->print_and_log("Total number of clients connected: %d\n", Server::g_clients.size());
}

int Client::set_recv_timeout_for_client(uint32_t time_in_sec)
{
    timeval timeout;
    timeout.tv_sec = time_in_sec;
    timeout.tv_usec = 0;

    if (setsockopt(this->get_client_socket(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
    {
        this->print_and_log("Failed to set recv timeout.\n");
        return FAILURE;
    }

    return SUCCESS;
}

void Client::set_poll_timeout(int timeout_in_sec)
{
    this->print_and_log("Poll timeout is set to %d seconds\n", timeout_in_sec);
    this->polltimeout = timeout_in_sec * 1000;
}

ssize_t Client::receive_data(uint8_t *buff, size_t buffSize)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    ssize_t receivedBytes = recv(this->get_client_socket(), buff, buffSize, 0);

    if (!memcmp(buff, "PING", 4))
    {
        uint8_t pong[4] = {'P', 'O', 'N', 'G'};
        write_to_client(pong, 4);
    }
    if (receivedBytes == 0)
    {
        this->print_and_log("Client disconnected gracefully: %s\nerrno: %d (%s)\n",
                            this->gateway_id, errno, strerror(errno));

        this->on_disconnect(); // Call on_disconnect() to handle cleanup and state updates
        this->gatewayStatus = Status::DISCONNECTED;
        // signal FUOTA state machine to stop (it may be waiting)
        if (fuota)
        {
            this->print_and_log("Signaling FUOTA thread to stop for gateway %s\n", this->gateway_id);
            fuota->ondemand_fuota_state = FUOTA_STATE::IDLE; // Reset FUOTA state to IDLE is it correct to do so? (added by Hari 16/07/26)
            fuota->thread_run.store(false, std::memory_order_release);
        }
    }
    else if (receivedBytes < 0)
    {
        this->client_get_time(this->time_str, 2);
        this->print_and_log("%s (%s) ", this->time_str.c_str(), this->gateway_id);

        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            this->print_and_log("(%s) -> Receive timeout no data received for client\n", this->gateway_id);
        }
        else
        {
            this->print_and_log("(%s) -> Receive error from clienterrno: %d (%s)\n",
                                this->gateway_id, errno, strerror(errno));
            this->on_disconnect(); // Call on_disconnect() to handle cleanup and state updates
            this->gatewayStatus = Status::DISCONNECTED;
        }
    }
    else
    {
        this->client_get_time(this->time_str, 2);
        this->print_and_log("[%s] RX: %s : %d =", this->now_ms().c_str(),
                            this->gateway_id, receivedBytes);
        this->print_Tx_Rx("[%s] RX: %s : %d =", this->now_ms().c_str(),
                          this->gateway_id, receivedBytes);

        for (int i = 0; i < receivedBytes; i++)
        {
            this->print_and_log(" %02X", buff[i]);
            this->print_Tx_Rx(" %02X", buff[i]);
        }
        this->print_and_log("\n");
        this->print_Tx_Rx("\n");

        // TO print TDC value for IP responses
        if (buff[21] == 0x0E && buff[22] == 0x01 && buff[20] == 0x01)
        {
            uint32_t tdc_raw =
                (static_cast<uint32_t>(buff[receivedBytes - 2]) << 24) | // MSB
                (static_cast<uint32_t>(buff[receivedBytes - 3]) << 16) |
                (static_cast<uint32_t>(buff[receivedBytes - 4]) << 8) |
                (static_cast<uint32_t>(buff[receivedBytes - 5])); // LSB

            this->print_and_log(
                "TDC VALUE RECEIVED: Gateway ID = %s, dec=%u, hex=0x%08X\n",
                this->gateway_id, tdc_raw, tdc_raw);
        }
    }

    return receivedBytes;
}

ssize_t Client::receive_data1(uint8_t *buff, size_t buffSize, std::chrono::steady_clock::time_point deadline)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // ✅ Compute remaining time from the ORIGINAL deadline (set once at TX time)
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
    {
        // Already expired — simulate a timeout immediately
        errno = EAGAIN;
        this->client_get_time(this->time_str, 2);
        this->print_and_log("%s (%s) ", this->time_str.c_str(), this->gateway_id);
        this->print_and_log("Receive timeout no data received for client %s\n", this->gateway_id);
        return -1;
    }

    auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
    struct timeval tv;
    tv.tv_sec = remaining.count() / 1'000'000;
    tv.tv_usec = remaining.count() % 1'000'000;

    // ✅ Override socket timeout with only the REMAINING window
    if (setsockopt(this->get_client_socket(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0)
    {
        this->print_and_log("setsockopt SO_RCVTIMEO failed: %s\n", strerror(errno));
    }

    ssize_t receivedBytes = recv(this->get_client_socket(), buff, buffSize, 0);

    if (!memcmp(buff, "PING", 4))
    {
        uint8_t pong[4] = {'P', 'O', 'N', 'G'};
        write_to_client(pong, 4);
    }
    if (receivedBytes == 0)
    {
        this->print_and_log("Client disconnected gracefully: %s\nerrno: %d (%s)\n", this->gateway_id, errno, strerror(errno));
        this->gatewayStatus = Status::DISCONNECTED;
        // signal FUOTA state machine to stop (it may be waiting)
        if (fuota)
        {
            this->print_and_log("Signaling FUOTA thread to stop for gateway %s\n", this->gateway_id);
            fuota->ondemand_fuota_state = FUOTA_STATE::IDLE; // Reset FUOTA state to IDLE is it correct to do so? (added by Hari 16/07/26)
            fuota->thread_run.store(false, std::memory_order_release);
        }
    }
    else if (receivedBytes < 0)
    {
        this->client_get_time(this->time_str, 2);
        this->print_and_log("%s (%s) ", this->time_str.c_str(), this->gateway_id);

        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            this->print_and_log("(%s) -> Receive timeout: no data received for client\n", this->gateway_id);
        }
        else
        {
            this->print_and_log("Receive error from client %s\nerrno: %d (%s)\n",
                                this->gateway_id, errno, strerror(errno));
            this->gatewayStatus = Status::DISCONNECTED;
        }
    }
    else
    {
        this->client_get_time(this->time_str, 2);
        this->print_and_log("[%s] RX: %s : %d =", this->now_ms().c_str(),
                            this->gateway_id, receivedBytes);
        this->print_Tx_Rx("[%s] RX: %s : %d =", this->now_ms().c_str(),
                          this->gateway_id, receivedBytes);

        for (int i = 0; i < receivedBytes; i++)
        {
            this->print_and_log(" %02X", buff[i]);
            this->print_Tx_Rx(" %02X", buff[i]);
        }
        this->print_and_log("\n");
        this->print_Tx_Rx("\n");

        // TO print TDC value for IP responses
        if (buff[21] == 0x0E && buff[22] == 0x01 && buff[20] == 0x01)
        {
            uint32_t tdc_raw =
                (static_cast<uint32_t>(buff[receivedBytes - 2]) << 24) | // MSB
                (static_cast<uint32_t>(buff[receivedBytes - 3]) << 16) |
                (static_cast<uint32_t>(buff[receivedBytes - 4]) << 8) |
                (static_cast<uint32_t>(buff[receivedBytes - 5])); // LSB

            this->print_and_log(
                "TDC VALUE RECEIVED: Gateway ID = %s, dec=%u, hex=0x%08X\n",
                this->gateway_id, tdc_raw, tdc_raw);
        }
    }

    return receivedBytes;
}

void Client::create_gateway_log_file()
{
    std::string base_folder = "Individual_Logs";
    std::string dcu_folder = base_folder + "/" + this->gateway_id;

    std::error_code ec;

    // Portable directory creation fallback (no std::filesystem)
    auto create_directories_fallback = [](const std::string &path,
                                          std::error_code &ec) -> bool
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
    };
    create_directories_fallback(dcu_folder, ec);

    if (!ec)
    {
        std::cout << "Directory created/exists: " << dcu_folder << std::endl;
    }
    else
    {
        std::cout << "Failed to create directory: " << ec.message() << std::endl;
        return;
    }

    std::string id_suffix = &this->gateway_id[8];
    std::string log_filename =
        dcu_folder + "/" + id_suffix + "_" + this->now() + ".txt";

    std::cout << "Opening log file: " << log_filename << std::endl;

    if (!this->open_log_file(log_filename))
    {
        std::cout << "Failed to open log file.\n";
        return;
    }

    this->print_and_log("Client connected %s\n", this->gateway_id);
}

void Client::create_gateway_Tx_Rx_log()
{
    std::string base_folder = "Tx_Rx_Logs";
    std::string dcu_folder = base_folder + "/" + this->gateway_id;

    std::error_code ec;

    // Portable directory creation fallback (no std::filesystem)
    auto create_directories_fallback = [](const std::string &path,
                                          std::error_code &ec) -> bool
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
    };
    create_directories_fallback(dcu_folder, ec);

    if (!ec)
    {
        std::cout << "Directory created/exists: " << dcu_folder << std::endl;
    }
    else
    {
        std::cout << "Failed to create directory: " << ec.message() << std::endl;
        return;
    }

    std::string id_suffix = &this->gateway_id[8];
    std::string log_filename =
        dcu_folder + "/" + id_suffix + "_" + this->now() + ".txt";

    std::cout << "Opening log file: " << log_filename << std::endl;

    if (!this->Open_Tx_Rx_log_file(log_filename))
    {
        std::cout << "Failed to open log file.\n";
        return;
    }

    this->print_and_log("Client connected %s\n", this->gateway_id);
}

int Client::initCommunication(uint8_t *buffer, ssize_t length)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    this->print_and_log("%s\n", buffer);

    if ((memcmp(buffer, "PGWID:3C", 8) == 0) && (length == 32))
    {
        char str[65];
        int val1, val2, val3;
        sscanf((char *)buffer, "%s %d %d %d", str, &val1, &val2, &val3);

        memcpy(this->gateway_id, &str[6], 16);
        memcpy(this->Source_ID, &str[14], 8);
        this->Source_ID[8] = '\0';
        memcpy(this->PAN_ID, &str[18], 4);
        this->PAN_ID[4] = '\0';
        memcpy(this->pgwid, str, 64);
        this->pgwid[64] = '\0';

        this->val1 = val1;
        this->val2 = val2;
        this->val3 = val3;

        this->gatewayIdStr = std::string(
            this->gateway_id); // Store GATEWAY ID as std::string for MQTT client
                               // ID/topic(added by Amith KN)

        this->print_and_log("gateway_id = %s\n", this->gateway_id);
        this->print_and_log("val1 = %d\n", val1);
        this->print_and_log("val2 = %d\n", val2);
        this->print_and_log("val3 = %d\n", val3);

        if (this->gatewayid_logging_enabled)
        {
            this->create_gateway_log_file();
            this->create_gateway_Tx_Rx_log();
        }
        this->register_client(this->gateway_id, this); // Add gateway info to Server::g_clients

        // 30/04/26 - Load cycle config for this gateway (DB first, config.json as fallback)
        this->load_mysql_config_from_file();
        this->load_cycle_config_for_gateway(this->gateway_id);

        // >>> ADDED 13/07/26 — try to restore a saved checkpoint for this gateway.
        this->on_reconnect();

        if (this->init_connection(val1, val2, val3) != RESUME_FUOTA &&
            (this->gatewayStatus != DISCONNECTED)) // initial pull function
            this->create_mqtt_client();            // Read from file and connect to broker

        this->stateInfo.currentState = ClientCurrentState::IDLE;
        this->stateInfo.timeoutState = ClientTimeoutState::TIMER_NONE;
    }
    else
    {
        this->print_and_log("Invalid gatewayid\n");
        return FAILURE;
    }

    return SUCCESS;
}

void Client::create_mqtt_client(void)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    this->set_mqtt_topic_and_client_id(this->gateway_id);
    this->load_mqtt_config_from_file();
    this->connect(this->mqtt_host.c_str(), this->mqtt_port, 120); // changed from 60 to 120 seconds for keep-alive
}

int Client::is_valid_packet(uint8_t *rx_buf, int length)
{
    this->print_and_log("[%s] Starting packet validation - Length: %d bytes\n",
                        __FUNCTION__, length);

    if ((rx_buf[0] == HES_START_BYTE) && ((rx_buf[1] + 1) == length) &&
        (rx_buf[17] == PUSH_DATA_START_BYTE)) // added by puneeth
    {
        this->print_and_log("[PUSH DATA PACKET] Detected push data packet\n");
        return SUCCESS;
    }
    else if ((rx_buf[0] == HES_START_BYTE) && ((rx_buf[1] + 1) == length))
    {
        if (this->need_to_validate_src_addr == true)
        {
            this->need_to_validate_src_addr = false;
            if (this->validate_source_address(rx_buf) == SUCCESS)
            {
                this->print_and_log("[PKT SUCCESS] ✅ Valid packet confirmed\n");
                return SUCCESS;
            }
        }
    }

    this->print_and_log("[PKT SRC_ADDR] ❌ Source address validation FAILED\n");
    return INVALID_RESPONSE;
}

int Client::Meter_Fuota_resp_validate(uint8_t *rx_buf, ssize_t length)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    if (this->stateInfo.targetState == ClientTargetState::PULL)
    {
        this->print_and_log("[HES PULL RESPONSE]\n");
        return INVALID_RESPONSE;
    }

    if ((rx_buf[2] == MESH_COMMISSION_PACKET_RESPONSE || rx_buf[2] == 0x12) && (this->meter_pkt_type + 1) == rx_buf[2])
    {
        this->print_and_log("[✅METER FUOTA RESPONSE] PARENT SET || HOP READ RESPONSE\n");
        return SUCCESS;
    }

    if ((rx_buf[2] == 0x09 || rx_buf[2] == 0x03) && rx_buf[length - 1] == 0x06)
    {
        this->print_and_log("[PKT TIMEOUT]\n");
        return TIMEOUT_RECEIVED;
    }
    else if ((rx_buf[2] == 0x03 || rx_buf[2] == 0x09) && rx_buf[length - 1] == 0x07)
    {
        this->print_and_log("[PKT COMMAND IN PROGRESS(0X07)]\n");
        return COMMAND_IN_PROGRESS;
    }
    else if (rx_buf[2] == 0x03)
    {
        this->print_and_log("[❌PMESH ERROR]\n");
        return PMESH_ERROR;
    }
    else if ((rx_buf[2] == MESH_COMMISSION_PACKET_RESPONSE) && (rx_buf[0] == HES_START_BYTE))
    {
        this->print_and_log("[✅MESH COMMISSION RESPONSE] Detected MESH COMMISSION RESPONSE packet\n");
        return SUCCESS;
    }
    else if ((rx_buf[2] == MESH_FUOTA_RESPONSE) && (rx_buf[0] == HES_START_BYTE) && ((this->meter_pkt_type + 1) == rx_buf[17]))
    {
        this->print_and_log("[✅METER FUOTA RESPONSE] Detected METER FUOTA RESPONSE packet\n");
        return SUCCESS;
    }

    this->print_and_log("[❌INVALID RESPONSE] Packet did not match any expected FUOTA response patterns\n");
    return INVALID_RESPONSE;
}

int Client::client_process_data(uint8_t *buff, ssize_t length)
{
    this->print_and_log("%s start:%d\n", __FUNCTION__, this->FUOTA_flag);

    if (this->Meter_Fuota_flag == 1)
    {
        this->print_and_log("[METER FUOTA PROCESS GOING ON]\n");
        return Meter_Fuota_resp_validate(buff, length);
    }
    if (length > 17 && buff[0] == PMESH_PUSH_START_BYTE &&
        buff[17] == PUSH_DATA_START_BYTE)
    {
        auto *resp = reinterpret_cast<const PushDataResponse *>(buff);
        std::string meter_mac_add = bytes_to_hex_string(resp->pmesh.destination_addr, 4);
        load_scaler_details_from_db(meter_mac_add.c_str(),
                                    this->gateway_id, this);
        this->process_push_data(buff, length, this->gateway_id);
        return PUSH_DATA_RECEIVED;
    }

    if (this->FUOTA_flag == 1)
    {
        this->print_and_log("[FUOTA PROCESS GOING ON]\n");
        return fuota_resp_validate(buff, length);
    }

    int ret = processPacketType(buff, length);
    if (ret != SUCCESS)
    {
        this->print_and_log("[RETURN VALUE of processPacketType] = 0x%02X\n", ret);
        return ret;
    }
    // Interpret incoming buffer as OtaCmdResponse structure
    OtaCmdResponse *response = reinterpret_cast<OtaCmdResponse *>(buff);

    switch (this->stateInfo.targetState)
    {
    case ClientTargetState::PULL:
    {

        this->print_and_log("Client target state: PULL\n");
        OtaAtCmdResponse *ota_atcmd_rsp =
            reinterpret_cast<OtaAtCmdResponse *>(buff);

        switch (this->stateInfo.currentState)
        {
        case ClientCurrentState::FUOTA_STATUS:
        {
            if (ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET_RESPONSE &&
                ota_atcmd_rsp->command == 0x9B && ota_atcmd_rsp->status == 0x00 &&
                ota_atcmd_rsp->data[0] == 0x00)
            {
                return SUCCESS;
            }
            else if (ota_atcmd_rsp->packet_type ==
                         MESH_COMMISSION_PACKET_RESPONSE &&
                     ota_atcmd_rsp->command == 0x9B &&
                     ota_atcmd_rsp->status == 0x00 &&
                     ota_atcmd_rsp->data[0] == 0x01)
            {
                return ENABLED;
            }
            else if ((ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET) &&
                     (buff[ota_atcmd_rsp->length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid fuota status response\n");
                return FAILURE;
            }
            break;
        }
        case ClientCurrentState::PARAM_CONFIG_READ:
        {
            if (ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET_RESPONSE &&
                ota_atcmd_rsp->command == 0xAC && ota_atcmd_rsp->status == 0x00 && ota_atcmd_rsp->length > 16)
            {
                this->dlms_parameter_config_data = ota_atcmd_rsp->data[0];
                return SUCCESS;
            }
            else if ((ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET) &&
                     (buff[ota_atcmd_rsp->length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid parameter config status response\n");
                return FAILURE;
            }
            break;
        }
        case ClientCurrentState::SOFT_RESET:
        {
            if (ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET_RESPONSE &&
                ota_atcmd_rsp->command == 0x01 && ota_atcmd_rsp->status == 0x00)
            {
                this->print_and_log("Soft reset successful\n");
                return SUCCESS;
            }
            else if ((ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET) &&
                     (buff[ota_atcmd_rsp->length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid Soft reset status response\n");
                return FAILURE;
            }
            break;
        }
        case ClientCurrentState::FREE_RF_QUEUE:
        {
            if (ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET_RESPONSE &&
                ota_atcmd_rsp->command == 0x1E && ota_atcmd_rsp->status == 0x00)
            {
                return SUCCESS;
            }
            else if ((ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET) &&
                     (buff[ota_atcmd_rsp->length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("❌ Invalid RF queue free response\n");
                return FAILURE;
            }
            break;
        }

        case ClientCurrentState::FUOTA_DISABLE:
        {
            if (ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET_RESPONSE &&
                ota_atcmd_rsp->command == 0x9B && ota_atcmd_rsp->status == 0x00)
            {
                return SUCCESS;
            }
            else if ((ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET) &&
                     (buff[ota_atcmd_rsp->length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("❌Invalid fuota disable response\n");
                return FAILURE;
            }
            break;
        }

        case ClientCurrentState::NAMEPLATE:
        {
            if (!this->currentNode)
            {
                this->print_and_log("ERROR: currentNode is NULL\n");
                return FAILURE;
            }

            auto *resp = reinterpret_cast<const PushDataResponse *>(buff);

            if ((resp->pmesh.start_byte == PMESH_PUSH_START_BYTE) &&
                (resp->dlms.start_byte == PULL_START_BYTE) &&
                (resp->pmesh.packet_type == MESH_DATA_RESPONSE))
            {
                if ((resp->dlms.frame_id == FI_INSTANT_DATA) &&
                    (resp->dlms.command == COMMAND_NAMEPLATE_PROFILE))
                {
                    if ((resp->dlms.no_of_records == 0x00) &&
                        ((resp->dlms.data[0] == 0x0E) && (resp->dlms.data[1] == 0x01) &&
                         (resp->dlms.data[2] == 0x28)))
                    {
                        return DLMS_ERROR;
                    }
                    if (tx_page_index_pull != response->data[3]) // page index mismatch
                    {
                        this->print_and_log(
                            "❌[PAGE INDEX MISMATCH] Expected: 0x%02X, Received: 0x%02X\n",
                            tx_page_index_pull, response->data[3]);
                        return PAGE_INDEX_MISMATCH;
                    }

                    return this->process_nameplate_data(this->currentNode, buff, length);
                }
                else if (resp->dlms.next_page_status == FI_INSTANT_DATA &&
                         resp->dlms.no_of_records == 0x01 &&
                         resp->dlms.data[0] == 0x25)
                {
                    return DLMS_CONNECTION_FAILED;
                }
            }
            else if ((resp->pmesh.packet_type == MESH_DATA_QUERY) &&
                     (buff[resp->pmesh.length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid nameplate response\n");
                return FAILURE;
            }
            break;
        }

        case ClientCurrentState::DLMS_CONNECT:
        {
            auto *resp = reinterpret_cast<const PushDataResponse *>(buff);

            if ((resp->dlms.start_byte == PULL_START_BYTE) &&
                (resp->pmesh.packet_type == MESH_DATA_RESPONSE))
            {
                if (resp->dlms.next_page_status == 0x00 ||
                    resp->dlms.next_page_status ==
                        0x02) // Status byte connect or Already connected
                {
                    this->print_and_log("DLMS connect success\n");
                    return SUCCESS;
                }
                else if (resp->dlms.next_page_status == 0x01) // Failure
                {
                    return DLMS_CONNECTION_FAILED;
                }
            }
            else if ((resp->pmesh.packet_type == MESH_DATA_QUERY) &&
                     (buff[resp->pmesh.length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid DLMS connect response\n");
                return FAILURE;
            }
            break;
        }

        case ClientCurrentState::INTERNAL_FV:
        {
            if (!this->currentNode)
            {
                this->print_and_log("ERROR: currentNode is NULL\n");
                return FAILURE;
            }

            if (ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET_RESPONSE &&
                ota_atcmd_rsp->status == 0x00)
            {
                memcpy(&this->currentNode->profile_data.internal_firmware_version,
                       &ota_atcmd_rsp->data[0], ota_atcmd_rsp->length - 16);
                this->print_and_log(
                    "IFV: %s\n",
                    this->currentNode->profile_data.internal_firmware_version);
                return SUCCESS;
            }
            else if ((ota_atcmd_rsp->packet_type == MESH_COMMISSION_PACKET) &&
                     (buff[ota_atcmd_rsp->length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid internal firmware version response\n");
                return FAILURE;
            }
            break;
        }
        case ClientCurrentState::METER_FIRMWARE_VERSION:
        {
            if (!this->currentNode)
            {
                this->print_and_log("ERROR: currentNode is NULL\n");
                return FAILURE;
            }

            if (ota_atcmd_rsp->packet_type == MESH_DATA_RESPONSE)
            {
                memcpy(&this->currentNode->profile_data.meter_firmware_version,
                       &ota_atcmd_rsp->data[13], ota_atcmd_rsp->data[12]);
                this->print_and_log(
                    "MFV: %s\n",
                    this->currentNode->profile_data.meter_firmware_version);
                return SUCCESS;
            }
            else if ((ota_atcmd_rsp->packet_type == MESH_DATA_QUERY) &&
                     (buff[ota_atcmd_rsp->length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid Meter firmware version response\n");
                return FAILURE;
            }
            break;
        }

        case ClientCurrentState::DAILY_LOAD:
        {
            if (!this->currentNode)
            {
                this->print_and_log("ERROR: currentNode is NULL\n");
                return FAILURE;
            }

            auto *resp = reinterpret_cast<const PushDataResponse *>(buff);

            if ((resp->pmesh.start_byte == PMESH_PUSH_START_BYTE) &&
                (resp->dlms.start_byte == PULL_START_BYTE) &&
                (resp->pmesh.packet_type == MESH_DATA_RESPONSE))
            {
                if ((resp->dlms.frame_id == FI_INSTANT_DATA) &&
                    (resp->dlms.command == COMMAND_DAILY_LOAD_PROFILE))
                {
                    if ((resp->dlms.no_of_records == 0x00) &&
                        ((resp->dlms.data[0] == 0x0E) && (resp->dlms.data[1] == 0x01) &&
                         (resp->dlms.data[2] == 0x28)))
                    {
                        return DLMS_ERROR;
                    }
                    if (tx_page_index_pull != response->data[3]) // page index mismatch
                    {
                        this->print_and_log(
                            "❌[PAGE INDEX MISMATCH] Expected: 0x%02X, Received: 0x%02X\n",
                            tx_page_index_pull, response->data[3]);
                        return PAGE_INDEX_MISMATCH;
                    }
                    return this->process_daily_load_data(this->currentNode, buff, length);
                }
                else if (resp->dlms.next_page_status == FI_INSTANT_DATA &&
                         resp->dlms.no_of_records == 0x01 &&
                         resp->dlms.data[0] == 0x25)
                {
                    return DLMS_CONNECTION_FAILED;
                }
            }
            else if ((resp->pmesh.packet_type == MESH_DATA_QUERY) &&
                     (buff[resp->pmesh.length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid daily load response\n");
                return FAILURE;
            }
            break;
        }

        case ClientCurrentState::BLOCK_LOAD:
        {
            if (!this->currentNode)
            {
                this->print_and_log("ERROR: currentNode is NULL\n");
                return FAILURE;
            }

            auto *resp = reinterpret_cast<const PushDataResponse *>(buff);

            if ((resp->pmesh.start_byte == PMESH_PUSH_START_BYTE) &&
                (resp->dlms.start_byte == PULL_START_BYTE) &&
                (resp->pmesh.packet_type == MESH_DATA_RESPONSE))
            {
                if ((resp->dlms.frame_id == FI_INSTANT_DATA) &&
                    (resp->dlms.command == COMMAND_BLOCK_LOAD_PROFILE))
                {
                    if ((resp->dlms.no_of_records == 0x00) &&
                        ((resp->dlms.data[0] == 0x0E) && (resp->dlms.data[1] == 0x01) &&
                         (resp->dlms.data[2] == 0x28)))
                    {
                        return DLMS_ERROR;
                    }
                    if (tx_page_index_pull != response->data[3]) // page index mismatch
                    {
                        this->print_and_log(
                            "❌[PAGE INDEX MISMATCH] Expected: 0x%02X, Received: 0x%02X\n",
                            tx_page_index_pull, response->data[3]);
                        return PAGE_INDEX_MISMATCH;
                    }

                    return this->process_block_load_data(this->currentNode, buff, length);
                }
                else if (resp->dlms.next_page_status == FI_INSTANT_DATA &&
                         resp->dlms.no_of_records == 0x01 &&
                         resp->dlms.data[0] == 0x25)
                {
                    return DLMS_CONNECTION_FAILED;
                }
            }
            else if ((resp->pmesh.packet_type == MESH_DATA_QUERY) &&
                     (buff[resp->pmesh.length] == PMESH_COMMAND_IN_PROGRESS))
            {
                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid daily load response\n");
                return FAILURE;
            }
            break;
        }

        case ClientCurrentState::BILLING_HISTORY:
        {
            if (!this->currentNode)
            {
                this->print_and_log("ERROR: currentNode is NULL\n");
                return FAILURE;
            }

            auto *resp = reinterpret_cast<const PushDataResponse *>(buff);

            if ((resp->pmesh.start_byte == PMESH_PUSH_START_BYTE) &&
                (resp->dlms.start_byte == PULL_START_BYTE) &&
                (resp->pmesh.packet_type == MESH_DATA_RESPONSE))
            {
                if ((resp->dlms.frame_id == FI_INSTANT_DATA) &&
                    (resp->dlms.command == COMMAND_BILLING_PROFILE))
                {
                    if ((resp->dlms.no_of_records == 0x00) &&
                        ((resp->dlms.data[0] == 0x0E) && (resp->dlms.data[1] == 0x01) &&
                         (resp->dlms.data[2] == 0x28)))
                    {
                        return DLMS_ERROR;
                    }
                    if (tx_page_index_pull != response->data[3]) // page index mismatch
                    {
                        this->print_and_log(
                            "❌[PAGE INDEX MISMATCH] Expected: 0x%02X, Received: 0x%02X\n",
                            tx_page_index_pull, response->data[3]);
                        return PAGE_INDEX_MISMATCH;
                    }

                    return this->process_billing_history_data(this->currentNode, buff,
                                                              length);
                }
                else if (resp->dlms.next_page_status == FI_INSTANT_DATA &&
                         resp->dlms.no_of_records == 0x01 &&
                         resp->dlms.data[0] == 0x25)
                {
                    return DLMS_CONNECTION_FAILED;
                }
            }
            else if ((resp->pmesh.packet_type == MESH_DATA_QUERY) &&
                     (buff[resp->pmesh.length] == PMESH_COMMAND_IN_PROGRESS))
            {

                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid daily load response\n");
                return FAILURE;
            }
            break;
        }

        case ClientCurrentState::INSTANTANEOUS_PROFILE:
        {
            if (!this->currentNode)
            {
                this->print_and_log("ERROR: currentNode is NULL\n");
                return FAILURE;
            }

            auto *resp = reinterpret_cast<const PushDataResponse *>(buff);

            if ((resp->pmesh.start_byte == PMESH_PUSH_START_BYTE) &&
                (resp->dlms.start_byte == PULL_START_BYTE) &&
                (resp->pmesh.packet_type == MESH_DATA_RESPONSE) &&
                (resp->dlms.frame_id == FI_CACHE_DATA) &&
                (resp->dlms.command == COMMAND_IP_PROFILE))
            {
                if (tx_page_index_pull != response->data[3]) // page index mismatch
                {
                    this->print_and_log(
                        "❌[PAGE INDEX MISMATCH] Expected: 0x%02X, Received: 0x%02X\n",
                        tx_page_index_pull, response->data[3]);
                    return PAGE_INDEX_MISMATCH;
                }
                return this->process_ip_profile_data(this->currentNode, buff, length);
            }
            else if ((resp->pmesh.packet_type == MESH_DATA_QUERY) &&
                     (buff[resp->pmesh.length] == PMESH_COMMAND_IN_PROGRESS))
            {

                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("Invalid Instantaneous profile response\n");
                return FAILURE;
            }
            break;
        }

        case ClientCurrentState::VOLTAGE_EVENT:
        case ClientCurrentState::CURRENT_EVENT:
        case ClientCurrentState::POWER_EVENT:
        case ClientCurrentState::TRANSACTION_EVENT:
        case ClientCurrentState::OTHER_EVENT:
        case ClientCurrentState::NON_ROLL_OVER_EVENT:
        case ClientCurrentState::CONTROL_EVENT:
        case ClientCurrentState::ALL_TAMPER_DATA:
        {
            if (!this->currentNode)
            {
                this->print_and_log("ERROR: currentNode is NULL\n");
                return FAILURE;
            }

            auto *resp = reinterpret_cast<const PushDataResponse *>(buff);
            int sub_command = 1;
            switch (this->stateInfo.currentState)
            {
            case ClientCurrentState::VOLTAGE_EVENT:
                if (resp->dlms.sub_command != SUB_COMMAND_VOLTAGE_EVENT)
                {
                    sub_command = 0;
                    this->print_and_log("Processing Voltage Event Profile Sub command mismatch\n");
                }
                break;
            case ClientCurrentState::CURRENT_EVENT:
                if (resp->dlms.sub_command != SUB_COMMAND_CURRENT_EVENT)
                {
                    sub_command = 0;
                    this->print_and_log("Processing Current Event Profile Sub command mismatch\n");
                }
                break;
            case ClientCurrentState::POWER_EVENT:
                if (resp->dlms.sub_command != SUB_COMMAND_POWER_EVENT)
                {
                    sub_command = 0;
                    this->print_and_log("Processing Power Event Profile Sub command mismatch\n");
                }
                break;
            case ClientCurrentState::TRANSACTION_EVENT:
                if (resp->dlms.sub_command != SUB_COMMAND_TRANSACTION_EVENT)
                {
                    sub_command = 0;
                    this->print_and_log("Processing Transaction Event Profile Sub command mismatch\n");
                }
                break;
            case ClientCurrentState::OTHER_EVENT:
                if (resp->dlms.sub_command != SUB_COMMAND_OTHER_EVENT)
                {
                    sub_command = 0;
                    this->print_and_log("Processing Other Event Profile Sub command mismatch\n");
                }
                break;
            case ClientCurrentState::NON_ROLL_OVER_EVENT:
                if (resp->dlms.sub_command != SUB_COMMAND_NON_ROLLOVER_EVENT)
                {
                    sub_command = 0;
                    this->print_and_log("Processing NON Roll Over Event Profile Sub command mismatch\n");
                }
                break;
            case ClientCurrentState::CONTROL_EVENT:
                if (resp->dlms.sub_command != SUB_COMMAND_CONTROL_EVENT)
                {
                    sub_command = 0;
                    this->print_and_log("Processing Control Event Profile Sub command mismatch\n");
                }
                break;
            case ClientCurrentState::ALL_TAMPER_DATA:
                if (resp->dlms.sub_command != SUB_COMMAND_ALL_TAMPER_VOLTAGE_EVENT &&
                    resp->dlms.sub_command != SUB_COMMAND_ALL_TAMPER_CURRENT_EVENT &&
                    resp->dlms.sub_command != SUB_COMMAND_ALL_TAMPER_POWER_EVENT &&
                    resp->dlms.sub_command != SUB_COMMAND_ALL_TAMPER_TRANSACTION_EVENT &&
                    resp->dlms.sub_command != SUB_COMMAND_ALL_TAMPER_OTHER_EVENT &&
                    resp->dlms.sub_command != SUB_COMMAND_ALL_TAMPER_NON_ROLLOVER_EVENT &&
                    resp->dlms.sub_command != SUB_COMMAND_ALL_TAMPER_CONTROL_EVENT)
                {
                    sub_command = 0;
                    this->print_and_log("Processing All Tamper Event Profile Sub command mismatch\n");
                }
                break;
            default:
                this->print_and_log("Unknown event profile type\n");
            }

            if ((resp->pmesh.start_byte == PMESH_PUSH_START_BYTE) &&
                (resp->dlms.start_byte == PULL_START_BYTE) &&
                (resp->pmesh.packet_type == MESH_DATA_RESPONSE) &&
                (resp->dlms.frame_id == FI_INSTANT_DATA) &&
                (resp->dlms.command == COMMAND_EVENT_PROFILE) && sub_command)
            {

                if (tx_page_index_pull != response->data[3]) // page index mismatch
                {
                    this->print_and_log(
                        "❌[PAGE INDEX MISMATCH] Expected: 0x%02X, Received: 0x%02X\n",
                        tx_page_index_pull, response->data[3]);
                    return PAGE_INDEX_MISMATCH;
                }
                // Basic packet integrity check
                if (length < 17)
                {
                    this->print_and_log("DLMS packet too short.\n");
                    return INVALID_RESPONSE;
                }

                // Find DLMS start byte
                uint8_t *dlms_data =
                    (uint8_t *)memchr(response->data, PULL_DATA_START_BYTE, length - 17);
                if (!dlms_data)
                {
                    this->print_and_log("DLMS start byte not found\n");
                    return INVALID_RESPONSE;
                }

                size_t dlms_offset = dlms_data - response->data;
                uint8_t page_index = dlms_data[3];
                this->print_and_log("[PAGE_INDEX] = %d\n", page_index);

                // Parse DLMS header and length verification
                uint16_t dlms_len =
                    (dlms_data[1] << 8) | dlms_data[2]; // big-endian length field
                // Ensure we have enough bytes for DLMS payload + checksum
                if ((size_t)(dlms_len + 1) > (size_t)(length - 17 - dlms_offset))
                {
                    this->print_and_log("DLMS payload length exceeds received length: "
                                        "dlms_len=%d, available=%d\n",
                                        dlms_len, length - 17 - dlms_offset);
                    return INVALID_RESPONSE;
                }
                int ret = this->process_event_profile_data(this->currentNode, buff, length);
                if (ret == FAILURE)
                {
                    return ret;
                }

                if (this->stateInfo.currentState == ClientCurrentState::ALL_TAMPER_DATA)
                {
                    this->parse_all_tamper_metadata(dlms_data, dlms_len);
                }
                else
                {
                    this->parse_Events_profile(dlms_data, dlms_len);
                }

                return ret;
            }
            else if ((resp->pmesh.packet_type == MESH_DATA_QUERY) &&
                     (buff[resp->pmesh.length] == PMESH_COMMAND_IN_PROGRESS))
            {

                return PMESH_COMMAND_IN_PROGRESS;
            }
            else
            {
                this->print_and_log("❌Invalid Event profile response\n");
                return FAILURE;
            }
            break;
        }

        default:
        {
            this->print_and_log("Invalid current state\n");
            break;
        }
        }
        break;
    }

    default:
    {
        this->print_and_log("Invalid target state\n");
        break;
    }
    }

    if (response->packet_type == 0x0E) // Ping Node
    {
        this->print_and_log("[PKT PING NODE]\n");
        return SUCCESS;
    }

    // Basic packet integrity check
    if (length < 17)
    {
        this->print_and_log("DLMS packet too short.\n");
        return INVALID_RESPONSE;
    }

    // validate for mesh data response
    switch (response->packet_type)
    {
    case MESH_DATA_RESPONSE:
    {
        if (response->remaining_pkt_cnt != 0 && response->data[7] == 0x01)
        {
            this->remaining_pkt_cnt = response->remaining_pkt_cnt;
            this->print_and_log("remaining pkt count:%d\n", this->remaining_pkt_cnt);
        }
        // Find DLMS start byte
        uint8_t *dlms_data =
            (uint8_t *)memchr(response->data, PULL_DATA_START_BYTE, length - 17);
        if (!dlms_data)
        {
            this->print_and_log("DLMS start byte not found\n");
            return INVALID_RESPONSE;
        }
        size_t dlms_offset = dlms_data - response->data;
        uint8_t page_index = dlms_data[3];
        this->print_and_log("[PAGE_INDEX] = %d\n", page_index);

        // Parse DLMS header and length verification
        uint16_t dlms_len =
            (dlms_data[1] << 8) | dlms_data[2]; // big-endian length field
        // Ensure we have enough bytes for DLMS payload + checksum
        if ((size_t)(dlms_len + 1) > (size_t)(length - 17 - dlms_offset))
        {
            this->print_and_log("DLMS payload length exceeds received length: "
                                "dlms_len=%d, available=%d\n",
                                dlms_len, length - 17 - dlms_offset);
            return INVALID_RESPONSE;
        }

        // Calculate checksum as LSB of the sum of DLMS payload bytes (all bytes
        // before checksum)
        uint32_t sum = 0;
        for (size_t i = 0; i < (size_t)dlms_len; ++i)
        {
            sum += dlms_data[i];
        }
        uint8_t checksum = static_cast<uint8_t>(sum & 0xFF);

        uint8_t actual_checksum = dlms_data[dlms_len];
        if (checksum != actual_checksum)
        {
            this->print_and_log("[❌CHECKSUM ERROR] calculated checksum = 0x%02X , "
                                "actual checksum = 0x%02X\n",
                                checksum, actual_checksum);
            return INVALID_RESPONSE;
        }

        // Ensure response data's DLMS length matches expected packet size
        if (((size_t)dlms_len + 1) != length - 17 - dlms_offset)
        {
            this->print_and_log("[❌DLMS length mismatch]: expected %d, got %d\n",
                                dlms_len, length - 17 - dlms_offset);
            return INVALID_RESPONSE;
        }

        // Select profile processing based on DLMS command type (e.g., NP, IP, BHP,
        // etc.)
        this->print_and_log("[FRAME ID] = 0x%02X, [DLMS_START_BYTE] = 0x%02X\n",
                            dlms_data[4], dlms_data[0]);

        if (dlms_data[4] == 0x0E)
        {
            if (tx_page_index != response->data[3]) // page index mismatch
            {
                this->print_and_log(
                    "❌[PAGE INDEX MISMATCH] Expected: 0x%02X, Received: 0x%02X\n",
                    tx_page_index, response->data[3]);
                return PAGE_INDEX_MISMATCH;
            }
            if (dlms_data[8] == 0x00)
            {
                this->print_and_log("[ZERO RECORDS IN DLMS RESPONSE]\n");
                return INVALID_RESPONSE;
            }
            switch (dlms_data[5])
            {
            case CMD_ID_NP_PROFILE:
            {
                this->print_and_log("[PROCESSING NAMEPLATE]\n");
                if (parse_nameplate_profile(dlms_data, dlms_len) == FAILURE)
                {
                    return INVALID_RESPONSE;
                }
                break;
            }

            case CMD_ID_IP_PROFILE:
            {
                this->print_and_log("[PROCESSING IP]\n");
                parse_instantaneous_profile(dlms_data, dlms_len);
                break;
            }
            case CMD_ID_DLP_PROFILE:
            {
                this->print_and_log("[PROCESSING DLP]\n");
                parse_daily_load_profile(dlms_data, dlms_len);
                break;
            }
            case CMD_ID_BLP_PROFILE:
            {
                this->print_and_log("[PROCESSING BLP]\n");
                parse_block_load_profile(dlms_data, dlms_len);
                break;
            }
            case CMD_ID_BH_PROFILE:
            {
                this->print_and_log("[PROCESSING BHP]\n");
                if (dlms_data[6] == 0x01)
                {
                    this->print_and_log("[BHP meta data pull]\n");
                    // parse billing meta data if sub command is 0x01

                    this->current_entries = ((uint32_t)dlms_data[17] << 24) |
                                            ((uint32_t)dlms_data[18] << 16) |
                                            ((uint32_t)dlms_data[19] << 8) |
                                            ((uint32_t)dlms_data[20]);
                    this->print_and_log("BHP CURRENT ENTRIES = %d\n", this->current_entries);
                    parse_billing_history_metadata(dlms_data, dlms_len);
                    return SUCCESS;
                }
                else
                {
                    parse_billing_history_profile(dlms_data, dlms_len);
                }
                break;
            }
            case CMD_ID_EVENT_PROFILE:
            {
                this->print_and_log("[PROCESSING EVENTS]\n");
                parse_Events_profile(dlms_data, dlms_len);
                break;
            }

            default:
                // Catch-all for unknown DLMS command types
                this->print_and_log("Unknown command type: %d\n", dlms_data[5]);
                return INVALID_RESPONSE;
            }
        }
        else if (response->data[4] == 0x0F)
        {
            switch (this->ODMState)
            {
            case ClientODMState::OBIS_READ_WRITE:
            {
                if (this->SUB_command != response->data[6] || this->Command != response->data[5])
                {
                    this->print_and_log("INVALID COMMAND =  0X%02X || SUB_COMMAND = 0X%02X\n", response->data[5], response->data[6]);
                    return INVALID_RESPONSE;
                }
                this->print_and_log("[FRAME ID] = 0x%02X\n", response->data[4]);
                return handle_single_obis_read(response, dlms_len);
                break;
            }
            case ClientODMState::METER_FIRMWARE_VERSION_READ:
            {
                if (response->data[6] != 0x01 || response->data[7] != 0x00 || response->data[8] != 0x01 || response->data[9] != 0x02)
                {
                    this->print_and_log("INVALID COMMAND =  0X%02X || SUB_COMMAND = 0X%02X\n", response->data[5], response->data[6]);
                    return INVALID_RESPONSE;
                }
                else
                {
                    this->fw_version = std::string(reinterpret_cast<char *>(response->data + 13), response->data[12]);
                    this->print_and_log("METER FIRMWARE VERSION = %s\n", this->fw_version.c_str());
                    return SUCCESS;
                }
            }
            default:
                this->print_and_log("INVALID ODM STATE =  0X%02X\n", this->ODMState);
                return INVALID_RESPONSE;
            }
        }
        else if (response->data[4] == FI_OBIS_CODES_SCALAR_LIST)
        {
            switch (response->data[5])
            {
            case CMD_ID_IP_PROFILE:
            {

                this->parse_instantaneous_scalar_profile(response);
            }
            break;
            case CMD_ID_BH_PROFILE:
            {

                this->parse_billing_scalar_profile(response);
            }
            break;
            case CMD_ID_DLP_PROFILE:
            {

                this->parse_daily_load_scalar_profile(response);
            }
            break;
            case CMD_ID_BLP_PROFILE:
            {

                this->parse_block_load_scalar_profile(response);
            }
            break;
            default:
                return INVALID_RESPONSE;
            }
        }
        else
            return INVALID_RESPONSE;

        // Successful
        if (response->data[7] > 0) // Next page status
        {
            this->print_and_log("[📄➡️NEXT_PAGE]\n");
            return SUCCES_NEXT_PAGE;
        }
        else
            return SUCCESS;
    }
    break;

    case MESH_COMMISSION_PACKET_RESPONSE:
    {
        // Validate that this response corresponds to the expected command (e.g., 0x1E for free queue)
        if (length < COMMISSIONING_PKT_RESPONSE + 3) // Ensure we have enough bytes for expected response fields
        {
            this->print_and_log("Commissioning packet response too short.\n");
            return INVALID_RESPONSE;
        }
        // validate parameter soft reset response
        if ((buff[COMMISSIONING_PKT_RESPONSE + 1] == 0x01) &&
            buff[COMMISSIONING_PKT_RESPONSE + 2] == 0x00)
        {
            this->print_and_log("parameter soft reset response successfully\n");
            return SUCCESS;
        }
        // validate parameter config response
        if ((buff[COMMISSIONING_PKT_RESPONSE + 1] == 0xAC) &&
            buff[COMMISSIONING_PKT_RESPONSE + 2] == 0x00)
        {
            this->dlms_parameter_config_data = buff[COMMISSIONING_PKT_RESPONSE + 3];
            this->print_and_log("parameter config response  successfully\n");
            return SUCCESS;
        }

        if ((buff[COMMISSIONING_PKT_RESPONSE + 1] == 0x1E) &&
            buff[COMMISSIONING_PKT_RESPONSE + 2] == 0x00)
        {
            this->print_and_log("rf queue freed successfully\n");
            return SUCCESS;
        }
        if ((buff[COMMISSIONING_PKT_RESPONSE + 1] == 0x1E) &&
            buff[COMMISSIONING_PKT_RESPONSE + 2] == 0x01)
        {
            this->print_and_log("Failed to free rf queue\n");
            return FAILED_RESPONSE;
        }
        // check of unsilence response
        if (buff[COMMISSIONING_PKT_RESPONSE + 3] == 0x01 && (buff[COMMISSIONING_PKT_RESPONSE + 1] == 0x9B) &&
            buff[COMMISSIONING_PKT_RESPONSE + 2] == 0x00)
        {
            this->print_and_log("meter is in silence mode\n");
            return SUCCESS;
        }
        if (buff[COMMISSIONING_PKT_RESPONSE + 3] == 0x00 && (buff[COMMISSIONING_PKT_RESPONSE + 1] == 0x9B) &&
            buff[COMMISSIONING_PKT_RESPONSE + 2] == 0x00)
        {
            this->print_and_log("meter is already unsilenced\n");
            return SUCCESS;
        }
        else if (buff[COMMISSIONING_PKT_RESPONSE + 1] == 0x9B && buff[COMMISSIONING_PKT_RESPONSE + 2] == 0x00)
        {
            // update data base
            return SUCCESS;
        }
        else if (buff[COMMISSIONING_PKT_RESPONSE + 1] == 0x9B && buff[COMMISSIONING_PKT_RESPONSE + 2] == 0x01)
        {
            this->print_and_log("❌ Exit Failed response\n");
            return FAILED_RESPONSE;
        }
        return FAILURE;
    }
    break;
    }
    return FAILURE;
}

int Client::validate_received_data(uint8_t *buffer, ssize_t length)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    int retval = is_valid_packet(buffer, length);

    switch (retval)
    {
    case SUCCESS:
        return this->client_process_data(buffer, length);
    case INVALID_RESPONSE:
        return INVALID_RESPONSE;
    default:
        this->print_and_log("[INVALID_RESPONSE]\n");
        return INVALID_RESPONSE;
    }

    return FAILURE;
}
int Client::fuota_Validate_packet(uint8_t *buff, ssize_t length)
{
    this->print_and_log("(%s) -> %s start\n", this->gateway_id, __FUNCTION__);
    if (length <= 0)
    {
        return FAILURE;
    }

    int error_code = buff[length - 1];
    // Echoed command packets (same packet type as the last TX command) are not
    // real target-node responses. They should be treated as delayed/in-progress
    // and let the FUOTA state machine ignore them instead of forcing retries.
    // if (buff[2] == 0x03 || buff[2] == 0x09 || buff[2] == 0x05 || buff[2] == 0x11)
    // {
    //     this->print_and_log("(%s) -> Echoed/delayed FUOTA command packet (0x%02X), treating it as in-progress\n", this->gateway_id, buff[2]);
    //     if (error_code == 0x07)
    //     {
    //         this->print_and_log("(%s) -> FUOTA command packet has error code: 0x%02X, treating it as in-progress\n", this->gateway_id, error_code);
    //         fuota->wait_after_flash(12, fuota->thread_run);
    //     }
    //     return FUOTA_IN_PROGRESS;
    // }

    // Expected response packet type is 0x04 for silence/parent read commands (TX pkt_type=0x03)
    // If we receive echoed command type (0x03, 0x09, 0x05, 0x11), treat as timeout/delayed
    // 0x11 (FUOTA_PARENT_CMD) can be echoed back with error codes by the device
    if ((buff[2] == 0x03 || buff[2] == 0x09 || buff[2] == 0x05 || buff[2] == 0x11))
    {
        switch (error_code)
        {
        case 0x00:
        {
            this->print_and_log("(%s) -> Start Byte Error state - Fuota validation of Response\n",
                                this->gateway_id);
            return FUOTA_IN_PROGRESS;
        }
        break;

        case 0x01:
        {
            this->print_and_log("(%s) -> Length Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_IN_PROGRESS;
        }
        break;

        case 0x02:
        {
            this->print_and_log("(%s) -> Packet Type Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_IN_PROGRESS;
        }
        break;
        case 0x03:
        {
            this->print_and_log(
                "(%s) -> Panid Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_IN_PROGRESS;
        }
        break;

        case 0x04:
        {
            this->print_and_log(
                "(%s) -> Source address Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_IN_PROGRESS;
        }
        break;

        case 0x05:
        {
            this->print_and_log(
                "(%s) -> router index Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_IN_PROGRESS;
        }
        break;

        case 0x0A:
        {
            this->print_and_log("(%s) -> Source and Destination Address Matching Error state "
                                "- Fuota validation of Response\n",
                                this->gateway_id);
            return FUOTA_IN_PROGRESS;
        }
        break;

        case 0x0B:
        {
            this->print_and_log(
                "(%s) -> Fuota Mode Disable Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_IN_PROGRESS;
        }
        break;

        case 0x0C:
        {
            this->print_and_log(
                "(%s) -> Fuota Mode Enable Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_IN_PROGRESS;
        }
        break;

        case 0x0E:
        {
            this->print_and_log(
                "(%s) -> Invalid AT_Command Access Type Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_FATAL_ERROR;
        }
        break;

        case 0x0F:
        {
            this->print_and_log(
                "(%s) -> Invalid AT_Command Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_FATAL_ERROR;
        }
        break;

        case 0x10:
        {
            this->print_and_log(
                "(%s) -> PMESH AT Parameter Value OutOf Range Error state - Fuota validation of Response\n", this->gateway_id);
            return FUOTA_FATAL_ERROR;
        }
        break;

        case 0x06:
        {
            bool primary_retry = (fuota->cntx.retry_count < fuota->cntx.max_retries);
            fuota->track_response_failure("DEVICE_TIMEOUT");

            this->print_and_log(
                "(%s) -> FUOTA TimeoutState - Response validation attempt %d/%d (%s)\n", this->gateway_id,
                primary_retry ? fuota->cntx.retry_count : fuota->cntx.alternate_retry,
                fuota->cntx.max_retries,
                primary_retry ? "primary-retry" : "alternate-retry");

            if (fuota->cntx.retry_count < fuota->cntx.max_retries)
            {
                this->print_and_log("(%s) -> Move to primary route path\n", this->gateway_id);
                fuota->cntx.silence_response_state.device_timeout_count++;
            }
            else if (fuota->cntx.alternate_retry < fuota->cntx.max_retries)
            {
                fuota->cntx.retry_count = 3;
                this->print_and_log("(%s) -> Move to alternate route path\n", this->gateway_id);
                fuota->prepare_alternate_route_retry(buff, length);
            }
            return e_success_2;
        }
        break;

        case 0x07:
        {
            fuota->track_response_failure("DELAYED_RESPONSE");
            this->print_and_log(
                "(%s) -> Fuota command in progress state (delayed response) - Fuota validation of Response\n", this->gateway_id);
            fuota->cntx.silence_response_state.delayed_response_count++;
            fuota->wait_after_flash(12, fuota->thread_run);
            return e_success_3;
        }
        break;

        default:
        {
            this->print_and_log("(%s) -> Unknown error code in FUOTA response: 0x%02X\n", this->gateway_id, error_code);
            return e_success_3;
        }
        break;
        }
    }

    if (buff[2] == 0x07 || buff[2] == 0x08)
    {
        this->print_and_log("(%s) -> Invalid Packet type in FUOTA response: 0x%02X, treating as processing failure for FSM cleanup\n", this->gateway_id, buff[2]);
        if (fuota)
        {
            fuota->track_response_failure("INVALID_RESPONSE");
        }
        return FUOTA_IN_PROGRESS;
    }
    return FUOTA_IN_PROGRESS;
}
int Client::fuota_resp_validate(uint8_t *buffer, ssize_t length)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    int retval = fuota_Validate_packet(buffer, length);

    if (fuota && fuota->current_active_request_id.load() < 0)
    {
        this->print_and_log("(%s) -> [NO ACTIVE FUOTA REQUEST] Ignoring FUOTA response validation because no active request exists\n", this->gateway_id);
        return e_success_0;
    }

    switch (retval)
    {
    case FUOTA_IN_PROGRESS:
    {
        return fuota->client_process_rf_fuota_data(buffer, length);
    }

    case FUOTA_TIMEOUT:
    {
        this->print_and_log("================= FUOTA TIMEOUT ============\n");
        this->set_recv_timeout_for_client(20);
        int ret = fuota->command_response_timeout_at_fuota();

        if (ret <= 0)
            return ret;

        return FUOTA_IN_PROGRESS;
    }

    case FUOTA_CMD_IN_PROG:
    {
        this->print_and_log("================= FUOTA CMDIN_PROGRESS ============\n");

        int ret2 = fuota->command_response_timeout_at_fuota();

        if (ret2 <= 0)
            return ret2;

        return FUOTA_IN_PROGRESS;
    }

    case FUOTA_FATAL_ERROR:
    {
        this->print_and_log("(%s) ->[FUOTA] Fatal error detected, routing through FUOTA timeout/cleanup state instead of hard-aborting the FSM.\n", this->gateway_id);
        if (fuota)
        {
            fuota->track_response_failure("INVALID_RESPONSE");
            fuota->waiting_for_response = false;
            fuota->stop_retry_context();
            fuota->handle_fuota_completion();
        }
        return FAILURE;
    }
    case INVALID_RESPONSE:
    {
        this->print_and_log("(%s) ->[FUOTA] Invalid response detected, routing through FUOTA timeout/cleanup state instead of hard-aborting the FSM.\n", this->gateway_id);
        if (fuota)
        {
            fuota->track_response_failure("INVALID_RESPONSE");
            fuota->waiting_for_response = false;
            fuota->stop_retry_context();
            fuota->handle_fuota_completion();
        }
        return FAILURE;
    }

    default:
        this->print_and_log("(%s) ->default fuota case\n", this->gateway_id);
        break;
    }
    return FAILURE;
}

int Client::client_received_data(uint8_t *buffer, ssize_t length)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    if (length > MAX_CLIENT_RX_BUFFER)
    {
        this->print_and_log("Abnormal data received\n");
        return 0;
    }

    // copy to member RX_buffer
    memset(this->client_rx_buffer, 0, sizeof(this->client_rx_buffer));

    if (this->comm_init_status)
    {
        this->comm_init_status = false;
        return this->initCommunication(buffer, length);
    }

    int offset = 0;
    int ret = 0;
    uint8_t loop = 10;
    int first_res_val = PUSH_DATA_RECEIVED;

    int return_value = INVALID_RESPONSE;

    while (length > offset)
    {
        if (!this->need_to_validate_src_addr)
            this->need_to_validate_src_addr = true;
        int len = buffer[offset + 1] + 1;
        ret = this->validate_received_data(&buffer[offset], len);
        if (ret == SUCCESS)
        {
            this->print_and_log("[FIRST SUCCESS RESPONSE]\n");
            first_res_val = ret;
            memcpy(this->client_rx_buffer, &buffer[offset], len);
            this->buffer_rx_length = len;
        }

        else if (ret != PUSH_DATA_RECEIVED && ret != INVALID_RESPONSE)
        {
            memset(this->client_rx_buffer, 0, sizeof(this->client_rx_buffer));
            this->print_and_log("[FAILED RESPONSES]\n");
            memcpy(this->client_rx_buffer, &buffer[offset], len);
            this->buffer_rx_length = len;
            return_value = ret;
        }
        else if (ret == PUSH_DATA_RECEIVED)
        {
            this->print_and_log("[PUSH DATA RECEIVED]\n");
            return_value = ret;
        }
        offset += len;
        if (loop-- == 0)
        {
            this->print_and_log("[❌EXITING LOOP,WRONG RESPONSE]\n");
            break;
        }
    }
    if (first_res_val == SUCCESS)
        return first_res_val;
    else
        return return_value;
}

int Client::receive_data_and_validate_response()
{
    this->print_and_log("%s start\n", __FUNCTION__);

    ssize_t rxLen = 0;
    uint8_t buffer[4096] = {0};
    rxLen = this->receive_data(buffer, sizeof(buffer));

    if (rxLen > 0)
    {
        return this->client_received_data(buffer, rxLen);
    }

    return POLL_TIMEOUT;
}

void Client::poll_timeout_handler(void)
{
    this->print_and_log("(%s) -> start: %s\n", this->gateway_id, __FUNCTION__);

    // **Guard against spurious TIMER_NONE when a FUOTA command is outstanding.**
    // Earlier logs showed the poll handler being entered with timeoutState==NONE
    // even though a FUOTA command had been sent and we were still waiting for a
    // response.  This can happen if another path resets the state or if the
    // timer was altered by mistake.  Force the correct state now so the switch
    // below will exercise the proper timeout-handling branch.
    if (FUOTA_flag == 1 && fuota && fuota->waiting_for_response && this->stateInfo.timeoutState != ClientTimeoutState::TIMER_FUOTA_RESPONSE)
    {
        this->print_and_log("(%s) -> [FIX] FUOTA waiting_for_response but timeoutState was %d, forcing TIMER_FUOTA_RESPONSE\n", this->gateway_id, this->stateInfo.timeoutState);
        this->stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;
    }

    uint8_t *payload = nullptr;
    uint16_t payload_len = 0;
    ClientTimeoutState currentTimeoutState = static_cast<ClientTimeoutState>(this->stateInfo.timeoutState);
    bool repeatTimeoutHandling = false;

    do
    {
        repeatTimeoutHandling = false;
        switch (currentTimeoutState)
        {
        case ClientTimeoutState::TIMER_PGWID_RX:
        {
            this->print_and_log("Timeout occurred: %d-second wait for PGWID reception expired for GATEWAY %s. Stopping client thread.\n",
                                this->polltimeout, this->gateway_id);
            this->gatewayStatus = Status::DISCONNECTED;
            break;
        }

        case ClientTimeoutState::TIMER_NONE:
        {
            this->print_and_log("Client timeout state: timer none\n");
            this->cleanup_push_profiles();

            // don't comment this log, it's useful to know when the client is idle and ready for new tasks
            if (ODM_Flag == 1 || FUOTA_flag == 1)
            {
                // **CRITICAL (27022026)**: If FUOTA is in progress and we're in TIMER_NONE,
                // update the state so future poll timeouts go through the correct branch.
                if (FUOTA_flag == 1)
                {
                    // if client is not actually waiting, we still need the state set
                    // because the FSM may still require a timeout-triggered retry.
                    ClientTimeoutState old = static_cast<ClientTimeoutState>(this->stateInfo.timeoutState);

                    this->stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;

                    currentTimeoutState = static_cast<ClientTimeoutState>(this->stateInfo.timeoutState);

                    this->print_and_log("(%s) -> [SANITY FIX] forced timeoutState %d->%d due to active FUOTA\n", this->gateway_id, old, this->stateInfo.timeoutState);

                    if (fuota && !fuota->waiting_for_response)
                    {
                        this->print_and_log("(%s) -> [SANITY FIX] FUOTA not waiting, handling timeout immediately\n", this->gateway_id);
                        repeatTimeoutHandling = true;
                        break;
                    }
                }

                this->print_and_log("(%s) -> On-demand cycle in progress (ODM:%d or FUOTA:%d).Skipping HES cycle scheduling\n", this->gateway_id, ODM_Flag, FUOTA_flag);
                break;
            }

            if (this->client_hes_cycle_schedule() == SUCCESS)
            {
                if (this->hes_start_cycle_activiy(this->gateway_id) == SUCCESS)
                {
                    this->mark_hes_cycle_done();
                }
            }
            break;
        }
        case ClientTimeoutState::TIMER_FUOTA_RESPONSE:
        {
            if (!fuota->waiting_for_response)
            {
                this->print_and_log("(%s) -> FUOTA response timeout but not waiting for response\n", this->gateway_id);
            }

            this->print_and_log("(%s) -> FUOTA response timeout, delegating retry decision to FUOTA timeout handler\n", this->gateway_id);
            if (fuota)
            {
                fuota->track_response_failure("POLL_TIMEOUT");
                this->print_and_log("(%s) -> [FUOTA] Tracked for FUOTA response timeout\n", this->gateway_id);
            }
            fuota->command_response_timeout_at_fuota();
            break;
        }

        default:
        {
            this->print_and_log("Default poll timeout\n");
            break;
        }
        }

        if (repeatTimeoutHandling)
        {
            currentTimeoutState = static_cast<ClientTimeoutState>(this->stateInfo.timeoutState);
        }
    } while (repeatTimeoutHandling);
}

void Client::client_get_time(std::string &time_str, int format_type)
{
    using namespace std::chrono;

    // Get current system time with milliseconds
    auto now = system_clock::now();
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;

    std::time_t t = system_clock::to_time_t(now);
    std::tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif

    std::ostringstream oss;

    if (format_type == 1)
    {
        // HH:MM:SS.mmm
        oss << std::setw(2) << std::setfill('0') << tm.tm_hour << ":"
            << std::setw(2) << std::setfill('0') << tm.tm_min << ":" << std::setw(2)
            << std::setfill('0') << tm.tm_sec << "." << std::setw(3)
            << std::setfill('0') << ms.count();
    }
    else if (format_type == 2)
    {
        // YYYY-MM-DD HH:MM:SS.mmm
        oss << (tm.tm_year + 1900) << "-" << std::setw(2) << std::setfill('0')
            << (tm.tm_mon + 1) << "-" << std::setw(2) << std::setfill('0')
            << tm.tm_mday << " " << std::setw(2) << std::setfill('0') << tm.tm_hour
            << ":" << std::setw(2) << std::setfill('0') << tm.tm_min << ":"
            << std::setw(2) << std::setfill('0') << tm.tm_sec << "." << std::setw(3)
            << std::setfill('0') << ms.count();
    }
    else
    {
        // Default HH:MM:SS.mmm
        oss << std::setw(2) << std::setfill('0') << tm.tm_hour << ":"
            << std::setw(2) << std::setfill('0') << tm.tm_min << ":" << std::setw(2)
            << std::setfill('0') << tm.tm_sec << "." << std::setw(3)
            << std::setfill('0') << ms.count();
    }

    time_str = oss.str();
}

int Client::write_to_client(uint8_t *buf, size_t length)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // If a FUOTA transaction is in progress and waiting for a response,
    // block other writers briefly to avoid concurrent silence/command collisions.
    // Wait up to 12 seconds (120 retries of 100ms) before proceeding.
    if (this->FUOTA_flag == 1 && this->fuota &&
        this->fuota->waiting_for_response)
    {
        constexpr int MAX_WAIT_MS = 12000;
        constexpr int SLEEP_MS = 100;
        int waited = 0;

        this->print_and_log(
            "%s: FUOTA in-progress, waiting for response (up to %d ms)\n",
            __FUNCTION__, MAX_WAIT_MS);

        while (this->fuota->waiting_for_response && waited < MAX_WAIT_MS)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(SLEEP_MS));
            waited += SLEEP_MS;
        }
        if (waited >= MAX_WAIT_MS)
        {
            this->print_and_log(
                "%s: waited %d ms for FUOTA response - TIMEOUT, clearing "
                "waiting_for_response flag to trigger retry logic\n",
                __FUNCTION__, waited);

            // Timeout occurred - record a POLL_TIMEOUT for FUOTA and clear
            // the waiting flag so FSM can retry.  This ensures the
            // per-response-type counters are incremented before the
            // FUOTA timeout handler makes retry/disconnect decisions.
            if (this->fuota)
            {
                this->fuota->track_response_failure("POLL_TIMEOUT");
            }
            this->fuota->waiting_for_response = false;

            // **CRITICAL**: Ensure timeoutState is set to TIMER_FUOTA_RESPONSE
            // so that the next poll_timeout_handler() call will properly invoke
            // FUOTA retry logic (not TIMER_NONE which doesn't handle FUOTA)
            this->stateInfo.timeoutState = ClientTimeoutState::TIMER_FUOTA_RESPONSE;

            this->print_and_log("(%s) -> FUOTA poll timeout detected; setting timeoutState=TIMER_FUOTA_RESPONSE for retry\n",
                                this->gateway_id);
        }
    }

    size_t total_written = 0;

    this->get_destination_address(buf);

    while (total_written < length)
    {
        // -----------changed by LHK  on 14-02-2024 to avoid SIGPIPE
        ssize_t written = send(this->client_socket, buf + total_written,
                               length - total_written, MSG_NOSIGNAL);

        this->client_get_time(this->time_str,
                              2); // Get current time in HH:MM:SS.mmm format
        this->print_and_log("[%s] TX: %s : %d =", this->time_str.c_str(),
                            this->gateway_id, length);
        this->print_Tx_Rx("[%s] TX: %s : %d =", this->time_str.c_str(),
                          this->gateway_id, length);

        for (size_t i = 0; i < length; i++)
        {
            this->print_and_log(" %02X", buf[i]);
            this->print_Tx_Rx(" %02X", buf[i]);
        }
        this->print_and_log("\n");
        this->print_Tx_Rx("\n");

        if (written < 0)
        {
            int err = errno;
            this->print_and_log("Send failed: %s (%d)\n", strerror(err), err);
            if (err == EPIPE || err == ECONNRESET)
            {
                this->print_and_log("Peer disconnected (EPIPE/ECONNRESET).\n");
                this->gatewayStatus = DISCONNECTED;
                return FAILURE;
            }
            return FAILURE;
        }
        else if (written == 0)
        {
            this->print_and_log(
                "Send returned 0 (possibly peer closed connection).\n");
            this->gatewayStatus = DISCONNECTED;
            return FAILURE;
        }

        total_written += written;
    }
    this->endtime = std::chrono::steady_clock::now() + std::chrono::seconds(this->poll_timeout);
    return SUCCESS;
}

// Utility: Split string by delimiter
std::vector<std::string> Client::split(const std::string &str, char delim) const
{
    std::vector<std::string> tokens;
    std::stringstream ss(str);
    std::string item;
    while (std::getline(ss, item, delim))
        tokens.push_back(item);
    return tokens;
}

// Check if there are any pending cancelled requests
bool Client::has_pending_cancel()
{
    std::lock_guard<std::mutex> lock(this->cancelled_mutex);
    return !this->cancelled_requests_odm
                .empty(); // Return true if there are cancelled requests
}

bool Client::has_pending_cancel_meter()
{
    std::lock_guard<std::mutex> lock(this->cancelled_mutex);
    return !this->cancelled_requests_meter
                .empty(); // Return true if there are cancelled requests
}

bool Client::has_pending_cancel_rf()
{
    std::lock_guard<std::mutex> lock(this->cancelled_mutex);
    return !this->cancelled_requests_rf
                .empty(); // Return true if there are cancelled requests
}

// Function to process all cancelled RF FUOTA requests
void Client::process_cancelled_rf_fuota_requests()
{
    while (true)
    {
        int cancelled_req_id = -1;
        char query[1024] = {};

        {
            // Thread-safe access to queue
            std::lock_guard<std::mutex> lock(this->cancelled_mutex);

            if (this->cancelled_requests_rf.empty())
                break;

            cancelled_req_id = std::stoi(this->cancelled_requests_rf.front());

            this->cancelled_requests_rf.pop();
        }

        this->print_and_log("[❌RF CANCELLED]: REQ_ID = %d updated in DB\n", cancelled_req_id);

        // Update DB immediately for cancelled request
        this->update_ondemand_RF_Fuota_upload_status(query, cancelled_req_id, REQUEST_CANCELLED, 4, true);
    }
}

// Function to process all cancelled Meter FUOTA requests
void Client::process_cancelled_meter_fuota_requests()
{
    while (true)
    {
        int cancelled_req_id = -1;

        {
            // Thread-safe access to queue
            std::lock_guard<std::mutex> lock(this->cancelled_mutex);

            if (this->cancelled_requests_meter.empty())
                break;

            cancelled_req_id =
                std::stoi(this->cancelled_requests_meter.front());

            this->cancelled_requests_meter.pop();
        }

        this->print_and_log(
            "[❌METER CANCELLED]: REQ_ID=%d updated in DB\n",
            cancelled_req_id);

        // Update DB immediately for cancelled request
        this->dlms_meter_fuota_upload(
            cancelled_req_id,
            REQUEST_CANCELLED,
            4);
    }
}

void Client::process_failed_requests()
{
    this->print_and_log("(%s) -> %s\n", this->gateway_id, __FUNCTION__);

    while (!this->Failed.empty())
    {

        // Get failed request
        const std::vector<uint8_t> &cmd_bytes = this->Failed.front();

        // Convert to string
        std::string cmd_str(cmd_bytes.begin(), cmd_bytes.end());

        // Split command
        std::vector<std::string> parts = split(cmd_str, ':');

        int request_id = -1;

        // ================= REQUEST ID VALIDATION =================
        if (!parts.empty() && !parts[0].empty())
        {
            bool is_digits = std::all_of(parts[0].begin(), parts[0].end(), ::isdigit);

            if (is_digits)
            {
                try
                {
                    request_id = std::stoi(parts[0]);
                }
                catch (const std::exception &e)
                {
                    print_and_log("❌ Invalid REQ_ID '%s': %s → using 0\n", parts[0].c_str(), e.what());
                }
            }
            else
            {
                print_and_log(
                    "⚠️ REQ_ID '%s' invalid (digits=%s, parts=%zu) → skipping\n",
                    parts[0].c_str(),
                    is_digits ? "YES" : "NO",
                    parts.size());

                this->Failed.pop();

                if (this->Failed.empty() && ODM_Flag == 1)
                {
                    ODM_Flag = 0;

                    insert_update_hes_nms_sync_time(this->gateway_id, 0);

                    Update_odm_status_flag(this->gateway_id, 0);

                    this->print_and_log("[ODM Flag] = [%d]\n", ODM_Flag);
                }

                continue;
            }
        }

        // ================= DOWNLOAD TYPE =================
        int download_type = 0;

        if (parts.size() > 4 && !parts[4].empty())
        {
            download_type = std::stoi(parts[4]);
        }

        // ================= LOG =================
        this->print_and_log("[❌FAILED]: REQ_ID=%d\n", request_id);

        // ================= STATUS UPDATE =================
        if (download_type == PING_NODE || download_type == PING_METER)
        {
            this->Update_dlms_on_demand_Ping_request_status(request_id, FAILED_INVALID_REQUEST);
        }
        else if (download_type == DATA_TYPE_RF_FIRMWARE_UPGRADE)
        {
            char query[1024] = {};
            this->update_ondemand_RF_Fuota_upload_status(query, request_id, METER_FUOTA_IN_PROGRESS, 4, true);
        }
        else if (download_type == DATA_TYPE_METER_FIRMWARE_UPGRADE)
        {
            this->dlms_meter_fuota_upload(request_id, RF_FUOTA_IN_PROGRESS, 4);
        }
        else
        {
            this->Update_dlms_on_demand_request_status(request_id, FAILED_INVALID_REQUEST, 0);
        }

        // ================= REMOVE PROCESSED ENTRY =================
        this->Failed.pop();

        // ================= RESET FLAGS IF QUEUE EMPTY =================
        if (this->Failed.empty() && ODM_Flag == 1)
        {
            ODM_Flag = 0;

            insert_update_hes_nms_sync_time(this->gateway_id, 0);

            Update_odm_status_flag(this->gateway_id, 0);

            this->print_and_log("[ODM Flag] = [%d]\n", ODM_Flag);
        }
    }
}

void Client::process_cancelled_odm_requests()
{
    this->print_and_log("(%s) -> %s\n", this->gateway_id, __FUNCTION__);

    while (true)
    {
        int cancelled_req_id = -1;

        {
            // Thread-safe queue access
            std::lock_guard<std::mutex> lock(this->cancelled_mutex);

            if (this->cancelled_requests_odm.empty())
                break;

            cancelled_req_id =
                std::stoi(this->cancelled_requests_odm.front());

            this->cancelled_requests_odm.pop();
        }

        this->print_and_log(
            "[❌CANCELLED]: REQ_ID=%d updated in DB\n",
            cancelled_req_id);

        // Update DB for cancelled ODM request
        this->Update_dlms_on_demand_request_status(
            cancelled_req_id,
            CANCELLED,
            0);
    }
}

void Client::process_ondemand_request(void)
{
    // Log function entry for debugging/tracing.
    this->print_and_log("%s start\n", __FUNCTION__);

    // Set flags if there are pending requests (check under lock)
    {
        std::lock_guard<std::mutex> qlock(this->queue_mutex);
        if (!this->RF_ONDEMANDQUEUE.empty() || !this->RF_RESUMEQUEUE.empty())
        {
            FUOTA_flag = 1;
            this->print_and_log("RF METERFUOTA FLAGSET\n");
        }
        else if (!this->Meter_FUOTA.empty())
        {
            Meter_Fuota_flag = 1;
            this->print_and_log("METER FUOTA FLAG SET\n");
        }
        if (!this->ODM.empty())
        {
            ODM_Flag = 1;
        }
    }

    auto now = std::chrono::system_clock::now();
    const auto timeout = std::chrono::minutes(2);
    // check for nms activity
    while (insert_update_hes_nms_sync_time(this->gateway_id, 1) != SUCCESS)
    {
        this->receive_data_and_validate_response();
        auto current = std::chrono::system_clock::now();
        if (current - now > timeout)
            break;
        sleep(30); // sleep for 30secs
    }

    this->print_and_log("Processing On-Demand request for GATEWAY ID : [%s]\n",
                        this->gateway_id);
    // Wait for eventfd signal (from validate_request_ids or queue enqueuing
    // event).
    eventfd_t u;
    eventfd_read(this->pfd[1].fd, &u); // pfd[1] is assumed ODM eventfd
    this->pfd[1].revents = 0;          // Clear pollfd event state

    // ================= TOP PRIORITY : CANCELLED REQUESTS =================

    //======================ODM CANCEL=================================
    this->process_cancelled_odm_requests();

    // ======================RF FUOTA PROCESSING======================
    if (this->FUOTA_flag == 1)
    {
        fuota->process_fuota_queue();
    }

    // ======================METER FUOTA PROCESSING======================
    if (this->Meter_Fuota_flag == 1 && this->Activation_flag != 1)
    {
        this->print_and_log("Processing Meter FUOTA queue\n");
        fuota->process_meter_fuota_queue();
    }

    // ======================ODM PROCESSING======================
    while (true)
    {
        if (has_pending_cancel())
        {
            this->print_and_log(
                "⏹️ [ODM] 🔄 INTERRUPTING ODM | Processing CANCEL request\n");
            return; // Exit ODM immediately
        }
        std::vector<uint8_t> cmd_bytes_copy;
        size_t qsize = 0;
        {
            std::lock_guard<std::mutex> qlock(this->queue_mutex);
            if (this->ODM.empty())
                break;
            cmd_bytes_copy = this->ODM.front();
            this->ODM.pop();
            qsize = this->ODM.size();
        }

        this->print_and_log("[QUEUE SIZE] ODM = %zu \n", qsize);
        // 🔥 PRIORITY CHECK

        this->client_get_time(this->time_str, 2);

        // Convert the vector of bytes into a std::string for easier processing and
        // parsing
        std::string cmd_str(cmd_bytes_copy.begin(), cmd_bytes_copy.end());

        // Split the converted command string by ':' delimiter into individual
        // parts/fields
        std::vector<std::string> parts = split(cmd_str, ':');

        // ========== VALIDATION: Check minimum required parts ==========
        if (parts.size() < 5)
        {
            this->print_and_log("⚠️ [ERROR] Malformed ODM message: insufficient parts (%zu < 5)\n", parts.size());
            this->Failed.push(cmd_bytes_copy);
            continue; // Skip this malformed message
        }

        // Initialize request_id to invalid/default value
        int request_id = -1;

        // If the parts vector is non-empty and first part is not empty, convert
        // first part to integer request ID
        if (parts.size() > 0 && !parts[0].empty())
        {
            try
            {
                request_id = std::stoi(parts[0]);
            }
            catch (const std::exception &e)
            {
                this->print_and_log("❌ Invalid REQ_ID '%s': %s\n", parts[0].c_str(), e.what());
                this->Failed.push(cmd_bytes_copy);
                continue; // Skip this malformed message
            }
        }

        // Log the current device ID, length of on-demand data, and the data itself
        // (context info)
        this->print_and_log(
            "[%s] [ODM START] : gateway_ID = %s | REQ_ID = %d | data = %s\n",
            this->time_str.c_str(), this->gateway_id, request_id,
            cmd_str.c_str());

        // Extract command from parts
        uint8_t download_data_type = 0;
        if (!parts[4].empty())
        {
            try
            {
                download_data_type = static_cast<uint8_t>(std::stoi(parts[4]));
            }
            catch (const std::exception &e)
            {
                this->print_and_log("❌ Invalid DOWNLOAD_TYPE '%s': %s\n", parts[4].c_str(), e.what());
                this->Failed.push(cmd_bytes_copy);
                continue; // Skip this malformed message
            }
        }
        this->tamper_download_type = download_data_type;
        this->pingnode_detail.ping_count = 0;

        if (download_data_type != PING_NODE && download_data_type != PING_METER)
            this->Update_dlms_on_demand_request_status(request_id, IN_PROGRESS, 0);

        this->DB_parameter.req_id = request_id;
        this->DB_parameter.gateway_id =
            parts[1].c_str(); // GATEWAY ID from parts[1]

        // Parse the meter MAC and serial from parts[3] which has format:
        // 1.3CC1F601000000483CC1F601A3535587;2.3CC1F601000000483CC1F601A35351803CC1F601A3535587
        // Extract the FIRST device (before the semicolon) which contains meter info
        std::string device_part = parts[3];
        size_t semicolon_pos = device_part.find(';');
        if (semicolon_pos != std::string::npos)
            device_part = device_part.substr(0, semicolon_pos);

        // Remove the path index prefix (e.g., "1." at the beginning)
        size_t dot_pos = device_part.find('.');
        if (dot_pos != std::string::npos && dot_pos + 1 < device_part.length())
            device_part = device_part.substr(dot_pos + 1);

        // Now device_part should be like: 3CC1F601000000483CC1F601A3535587
        // Extract last 8 bytes as meter MAC (as hex string)
        if (device_part.length() >= 16) // 8 bytes = 16 hex characters
        {
            this->DB_parameter.meter_mac_address = device_part.substr(
                device_part.length() - 16); // Last 16 chars = last 8 bytes
            // Extract last 4 bytes as serial (as hex string) from the full device
            // part
            this->DB_parameter.meter_serial_no = device_part.substr(
                device_part.length() - 8); // Last 8 chars = last 4 bytes
        }
        else
        {
            this->print_and_log("⚠️ [ERROR] Invalid device format in parts[3]: %s\n",
                                parts[3].c_str());
            this->DB_parameter.meter_mac_address = "";
            this->DB_parameter.meter_serial_no = "";
        }

        if (download_data_type == PING_NODE || download_data_type == PING_METER)
        {
            // Log PING_NODE details for debugging
            ping_node_details(parts, this->DB_parameter);
        }

        if (download_data_type == PING_NODE)
        {
            this->print_and_log("🔄 [PING NODE] Processing PING_NODE command\n");
            // VALIDATION: Check parts[5] and parts[6] exist
            if (parts.size() <= 6)
            {
                this->print_and_log("⚠️ [ERROR] PING_NODE: missing COMMAND (parts[5]) or COUNT (parts[6])\n");
                this->Failed.push(cmd_bytes_copy);
                continue; // Skip this malformed message
            }

            // Extract PING_NODE command data from parts[5] (hex string) and convert
            // to binary buffer
            std::vector<uint8_t> command_data;
            size_t cmd_len = 0;
            if (parts.size() > 5 && !parts[5].empty())
                cmd_len = parts[5].length() / 2;
            if (cmd_len > 0)
            {
                command_data.resize(cmd_len);
                Utility::convert_asc_hex_string_to_bytes(
                    command_data.data(), (uint8_t *)parts[5].c_str(),
                    static_cast<uint32_t>(cmd_len));
            }

            // Get repeat count from parts[6] - number of times to send PING command
            uint8_t count = 0;
            if (!parts[6].empty())
            {
                try
                {
                    count = static_cast<uint8_t>(std::stoi(parts[6]));
                }
                catch (const std::exception &e)
                {
                    this->print_and_log("❌ Invalid PING count '%s': %s\n", parts[6].c_str(), e.what());
                    this->Failed.push(cmd_bytes_copy);
                    continue; // Skip this malformed message
                }
            }

            // Send PING_NODE command 'count' times to ensure reliable delivery in
            // mesh network
            while (count)
            {
                this->print_and_log(
                    "🔄 [PING NODE] Sending ping, remaining count: %d\n", count);
                Process_ODM_request(command_data.data(), command_data.size(),
                                    request_id, download_data_type);
                count--;                            // Decrement repeat counter
                this->pingnode_detail.ping_count++; // Increment ping count statistic
            }
            this->pingnode_detail.ping_count = 0; // Reset ping count after sending
        }

        else
        {
            // --- Create PMESH packet using clean function ---
            // VALIDATION: Check parts[2] for PATH_COUNT (size already validated >= 5)
            if (!parts[2].empty())
            {
                try
                {
                    this->Path_count = std::stoi(parts[2]); // Number of paths from parts[2]
                }
                catch (const std::exception &e)
                {
                    this->print_and_log("❌ Invalid PATH_COUNT '%s': %s\n", parts[2].c_str(), e.what());
                    this->Failed.push(cmd_bytes_copy);
                    continue; // Skip this malformed message
                }
            }
            else
            {
                this->print_and_log("⚠️ [ERROR] Missing PATH_COUNT in parts[2]\n");
                this->Failed.push(cmd_bytes_copy);
                continue; // Skip this malformed message
            }
            this->last_command_payload.clear();
            // SAFE: size validated >= 5, so parts[3] exists
            this->Paths = parts[3]; // Full DEST_ADDR field from parts[3]
            this->last_command_payload = build_pmesh_frame(parts);
            //  Send the framed PMESH packet to the client and process responses
            Process_ODM_request(this->last_command_payload.data(),
                                this->last_command_payload.size(), request_id,
                                download_data_type);
        }

        this->client_get_time(this->time_str, 2);
        // Log details: request ID, original command string, length of decoded hex
        // data, and total bytes in the command
        clear_profile_for_type(download_data_type); // Clear any existing profile for this type before processing new command
        this->print_and_log("[%s] [ODM END]: REQ_ID = %d || Command = %s || "
                            "HexDataLen = %zu || DataLen = %d\n",
                            this->time_str.c_str(), request_id, cmd_str.c_str(),
                            parts[3].length(),
                            static_cast<int>(cmd_bytes_copy.size()));

        if (this->gatewayStatus == DISCONNECTED)
            break;
        // The command was already removed from the queue earlier (copied and popped
        // under lock).
        if (this->ODM.empty())
        {
            ODM_Flag = 0;
            insert_update_hes_nms_sync_time(this->gateway_id, 0);
            Update_odm_status_flag(this->gateway_id, 0);
            this->print_and_log("[ODM Flag] = [%d]\n", ODM_Flag);
        }
    }
    // Reset flags if queues are empty
    {
        std::lock_guard<std::mutex> qlock(this->queue_mutex);
        if (this->RF_ONDEMANDQUEUE.empty() && FUOTA_flag != 1)
        {
            this->print_and_log("rf fuota queue empty!\n");
            // Check if resume queue is not empty, dequeue from resume queue
            if (!this->RF_RESUMEQUEUE.empty())
            {
                this->print_and_log(
                    "Resume queue not empty, dequeuing request from resume queue.\n");
                // Dequeue and process next resume FUOTA request
                std::vector<uint8_t> local_cmd;
                {
                    std::lock_guard<std::mutex> qlock(this->queue_mutex);
                    if (!this->RF_RESUMEQUEUE.empty())
                    {
                        local_cmd = this->RF_RESUMEQUEUE.front();
                        this->RF_RESUMEQUEUE.pop();
                    }
                }
                if (!local_cmd.empty())
                {
                    std::string cmd_str(local_cmd.begin(), local_cmd.end());
                    // Parse and process the resume FUOTA command as in init_connection
                    std::vector<std::string> parts = split(cmd_str, ':');
                    if (parts.size() >= 7)
                    {
                        try
                        {
                            this->request_id = std::stoi(parts[0]);
                        }
                        catch (...)
                        {
                        }
                        if (parts.size() > 5)
                            this->firmware_path = parts[5];
                        if (parts.size() > 6 && !parts[6].empty())
                        {
                            this->firmware_filename = parts[6];
                            fuota->resume_file_name = parts[6];
                        }
                        fuota->create_request_context(this->request_id);
                        fuota->switch_to_request(this->request_id);
                        unsigned char target_mac_address[17] = {0};
                        fuota->resume_rf_fuota_pending_state_process(
                            (unsigned char *)this->gateway_id, target_mac_address,
                            this->request_id, this->firmware_path, this->firmware_filename);
                    }
                }
            }
            else
            {
                FUOTA_flag = 0;
                this->print_and_log("[FUOTA Flag] = [%d]\n", FUOTA_flag);
            }
        }
    }
}

std::string Client::bytes_to_hex_string(const uint8_t *data, size_t len) const
{
    std::string out;
    out.reserve(len * 2);
    static const char *hex = "0123456789ABCDEF";
    for (size_t i = 0; i < len; ++i)
    {
        uint8_t b = data[i];
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0x0F]);
    }
    return out;
}

std::vector<uint8_t> Client::build_odm_pmesh_packet(const PMeshHeader &header,
                                                    const uint8_t *command,
                                                    size_t command_len)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    size_t pmh_len;
    if (header.hop_count > 0)
        pmh_len =
            13 + header.hop_count * 4; // Fixed PMESH header length + hop_count*4
    else
        pmh_len = 13 + 4;
    size_t total_len = pmh_len + command_len;

    std::vector<uint8_t> packet(total_len, 0);

    // Fill PMESH header
    packet[0] = header.start_byte;
    packet[1] = static_cast<uint8_t>(total_len - 1);
    packet[2] = header.packet_type;
    memcpy(&packet[3], header.pan_id, 4);
    memcpy(&packet[7], header.source_address, 4);
    packet[11] = header.router_index;
    packet[12] = header.hop_count;
    if (header.hop_count > 0 && !header.dest_address.empty())
        memcpy(&packet[13], header.dest_address.data(), header.hop_count * 4);
    else
        memcpy(&packet[13], header.dest_address.data(), 4);

    this->Pmesh_header.resize(pmh_len);
    memcpy(this->Pmesh_header.data(), packet.data(), pmh_len);
    // Copy command after PMESH header
    memcpy(&packet[pmh_len], command, command_len);
    return packet;
}

std::vector<uint8_t>
Client::build_pmesh_frame(const std::vector<std::string> &parts)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    Client::PMeshHeader header{};
    uint8_t command[256] = {0};

    /* ---------------- Decode command payload ---------------- */
    if (parts.size() > 5 && !parts[5].empty())
    {
        Utility::convert_asc_hex_string_to_bytes(
            command, reinterpret_cast<const uint8_t *>(parts[5].c_str()),
            parts[5].length() / 2);
    }

    /* ---------------- PMESH Header ---------------- */
    header.start_byte = 0x2E;

    // Packet type
    header.packet_type = (parts[4] == "13") ? 0x0D : 0x07;

    // PAN ID (00 00 + last 2 bytes of gateway ID)
    header.pan_id[0] = 0x00;
    header.pan_id[1] = 0x00;

    std::string hex_str = parts[1].substr(parts[1].length() - 4, 4);
    Utility::convert_asc_hex_string_to_bytes(
        &header.pan_id[2], reinterpret_cast<const uint8_t *>(hex_str.c_str()),
        hex_str.length() / 2);

    // Source address = last 4 bytes of gateway ID
    hex_str = parts[1].substr(parts[1].length() - 8, 8);
    Utility::convert_asc_hex_string_to_bytes(
        header.source_address, reinterpret_cast<const uint8_t *>(hex_str.c_str()),
        hex_str.length() / 2);

    header.router_index = 0x00;

    /* ---------------- Destination path handling ---------------- */
    header.dest_address.clear();
    header.hop_count = 0;

    uint8_t path_index = 0;
    // parts[3] = DEST_ADDR field (hopCount.addressBlob;hopCount.addressBlob;...)

    if (!get_dest_address_by_index(header.dest_address, header.hop_count,
                                   parts[3], path_index))
    {
        this->print_and_log("🚫 FAILED TO BUILD DEST ADDRESS | PATH INDEX=%zu\n",
                            path_index);
        return {};
    }

    this->print_and_log(
        "✅ PMESH DEST OK | PATH_INDEX=%zu HOPS=%u DEST_BYTES=%zu\n", path_index,
        header.hop_count, header.dest_address.size());

    /* ---------------- Build frame ---------------- */
    uint8_t download_data_type = 0;
    download_data_type = static_cast<uint8_t>(std::stoi(parts[4]));

    if (download_data_type == DATA_TYPE_RTC_WRITE)
    {
        uint32_t current_time = static_cast<uint32_t>(time(nullptr));
        // Convert Unix epoch → DLMS epoch (2000) and adjust to IST
        current_time = current_time - 946684800 + 19800;
        uint8_t time_bytes[4];

        time_bytes[0] = (current_time >> 24) & 0xFF;
        time_bytes[1] = (current_time >> 16) & 0xFF;
        time_bytes[2] = (current_time >> 8) & 0xFF;
        time_bytes[3] = current_time & 0xFF;

        memcpy(&command[13], time_bytes, 4);
        uint8_t checksum = 0;

        for (int i = 0; i < 17; i++) // exclude last checksum byte
        {
            checksum += command[i];
        }

        command[17] = checksum;
        this->print_and_log("TIME = 0x%08X \n", current_time);
    }

    if (download_data_type >= 6 && download_data_type <= 12)
    {
        this->print_and_log("🔄 [TAMPER REQUEST FOR INDIVIDUAL PROFILE]\n");

        const std::string &tamper_cmd = parts[5]; // raw tamper command from request

        /* ---------------------------------------------------------------
         * Build and store the full PMESH frame for the actual data-fetch
         * command (all_tamper_cmd).  process_tamper_profile() uses this
         * regardless of whether we got the current_record from DB or RF.
         * --------------------------------------------------------------- */
        size_t tamper_len = tamper_cmd.length() / 2;
        std::vector<uint8_t> tamper_bytes(tamper_len);
        Utility::convert_asc_hex_string_to_bytes(
            tamper_bytes.data(), (uint8_t *)tamper_cmd.c_str(),
            static_cast<uint32_t>(tamper_len));

        std::vector<uint8_t> full_frame =
            build_odm_pmesh_packet(header, tamper_bytes.data(), tamper_bytes.size());
        this->all_tamper_cmd =
            this->bytes_to_hex_string(full_frame.data(), full_frame.size());

        /* ---------------------------------------------------------------
         * Check the second-to-last byte of the raw tamper command:
         *   0xFF -> no explicit record limit requested, keep existing flow
         *   else -> caller wants only this many records pulled; remember it
         *           so we can cap No_of_tamp_records later instead of using
         *           the full 0xFF ("use event_current_entries / all") path.
         * --------------------------------------------------------------- */
        if (tamper_bytes.size() >= 2)
        {
            this->No_of_tamp_records = tamper_bytes[tamper_bytes.size() - 2];
            this->print_and_log("[NO OF RECORDS USER REQUESTED] = 0x%02X\n", this->No_of_tamp_records);
        }

        /* ---------------------------------------------------------------
         * profile_index: maps download_data_type 6-12 → array index 0-6
         *   0 = voltage, 1 = current, 2 = power, 3 = transaction,
         *   4 = other,   5 = non_roll_over,       6 = control
         * (matches event_current_entries[] and dlms_all_tamper columns)
         * --------------------------------------------------------------- */
        const uint8_t profile_index =
            static_cast<uint8_t>(download_data_type - 6);

        /* ---------------------------------------------------------------
         * DB-CACHE LOOKUP
         * Step 1 — hit the in-memory cache if it belongs to this meter
         *          and was populated recently.
         * Step 2 — if cache is cold/stale, query dlms_all_tamper once to
         *          warm it up for all 7 profiles at once.
         * Step 3 — freshness gate: if last_download_time in DB is >= 24 h
         *          old, fall through to RF metadata command.
         * --------------------------------------------------------------- */
        bool cache_fresh = false;

        // Check whether the in-memory cache is already warm for this meter
        bool cache_belongs_to_meter =
            tamper_cache_.loaded &&
            tamper_cache_.meter_mac == this->DB_parameter.meter_mac_address &&
            tamper_cache_.gateway_id == this->DB_parameter.gateway_id;

        if (!cache_belongs_to_meter)
        {
            // Cache is cold or belongs to a different meter — query DB
            this->print_and_log("[TAMPER CACHE] Cold cache — querying dlms_all_tamper\n");
            fetch_tamper_profile_from_db(); // populates tamper_cache_ if row exists(made few changes to this function on 14/07/26)
        }

        // Now evaluate freshness (works whether cache was already warm or
        // just loaded from DB in the step above)
        if (tamper_cache_.loaded &&
            tamper_cache_.meter_mac == this->DB_parameter.meter_mac_address &&
            tamper_cache_.gateway_id == this->DB_parameter.gateway_id &&
            is_within_24h(tamper_cache_.last_download_time))
        {
            cache_fresh = true;
        }

        if (cache_fresh)
        {
            /* -----------------------------------------------------------
             * DB-cache HIT and data is fresh (< 24 h).
             * Feed the cached current_record into event_current_entries so
             * that process_tamper_profile() uses it via the 0xFF path.
             * Set tamper_db_cache_used_ = true so Process_ODM_request()
             * skips the RF send and calls process_tamper_profile() directly.
             * ----------------------------------------------------------- */
            const int cached_val = tamper_cache_.current_record[profile_index];
            this->event_no_of_index[profile_index] = tamper_cache_.no_of_records[profile_index]; // Store the cached value in event_no_of_index for later use(14/07/26)
            this->event_current_entries[profile_index] =
                static_cast<uint8_t>(cached_val);
            this->tamper_db_cache_used_ = true;

            this->print_and_log(
                "✅ [TAMPER CACHE HIT] profile=%u current_record=%d "
                "(ts='%s') — skipping RF metadata\n",
                profile_index, cached_val,
                tamper_cache_.last_download_time.c_str());

            /* Return the all-tamper metadata frame as a placeholder; it
             * will never actually be sent because Process_ODM_request()
             * exits early on tamper_db_cache_used_ == true.             */
            static const uint8_t placeholder_cmd[] = {0x2B, 0x07, 0x00, 0x0E,
                                                      0x08, 0x00, 0x00, 0x48};
            return build_odm_pmesh_packet(header, placeholder_cmd,
                                          sizeof(placeholder_cmd));
        }

        /* ---------------------------------------------------------------
         * DB-cache MISS or data is stale (>= 24 h).
         * Fall back to the original RF-based all-tamper metadata command.
         * Process_ODM_request() will send it; on SUCCESS the main loop
         * will update the DB and sync the cache before calling
         * process_tamper_profile().
         * --------------------------------------------------------------- */
        this->tamper_db_cache_used_ = false;

        this->print_and_log(
            "⚠️ [TAMPER CACHE MISS/STALE] profile=%u — sending all-tamper "
            "metadata cmd over RF\n",
            profile_index);

        // Send all tamper command: 2B 07 00 0E 08 00 00 48
        static const uint8_t framed_cmd[] = {0x2B, 0x07, 0x00, 0x0E,
                                             0x08, 0x00, 0x00, 0x48};
        return build_odm_pmesh_packet(header, framed_cmd, sizeof(framed_cmd));
    }

    if (download_data_type >= 14 && download_data_type <= 26)
    {
        this->SUB_command = command[5]; // Extract SUB_COMMAND from the last 5th byte of the command
        this->Command = command[4];     // Extract COMMAND from the last 4th byte of the command
        this->print_and_log("🔍 STORED [COMMAND] = 0x%02X\n", this->Command);
        this->print_and_log("🔍 STORED [SUB_COMMAND] = 0x%02X\n", this->SUB_command);
    }

    return build_odm_pmesh_packet(header, command, parts[5].length() / 2);
}

bool Client::reframe_pmesh_route(std::vector<uint8_t> &packet,
                                 const std::vector<uint8_t> &new_dest,
                                 uint8_t new_hop_count)
{
    // Minimum PMESH size safety
    if (packet.size() < 17)
    {
        this->print_and_log("🚫 PACKET TOO SMALL TO REFRAME [%d]\n", packet.size());
        return false;
    }

    // Old hop count
    uint8_t old_hop = packet[12];

    size_t old_dest_len = (old_hop == 0) ? 4 : (old_hop) * 4;
    size_t new_dest_len = (new_hop_count == 0) ? 4 : (new_hop_count) * 4;

    this->print_and_log("[NEW_DEST_SIZE] = %zu | [new_dest_len] = %zu\n",
                        new_dest.size(), new_dest_len);
    if (new_dest.size() != new_dest_len)
        return false;

    size_t dest_offset = 13;

    // 1️⃣ Remove old destination
    packet.erase(packet.begin() + dest_offset,
                 packet.begin() + dest_offset + old_dest_len);

    // 2️⃣ Insert new destination
    packet.insert(packet.begin() + dest_offset, new_dest.begin(), new_dest.end());

    // 3️⃣ Update hop count
    packet[12] = new_hop_count;

    // 4️⃣ Update length byte
    packet[1] = static_cast<uint8_t>(packet.size() - 1);

    return true;
}

bool Client::get_dest_address_by_index(std::vector<uint8_t> &dest_address,
                                       uint8_t &hop_count,
                                       const std::string &dest_field,
                                       uint8_t index)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    dest_address.clear();
    hop_count = 0;

    /* ---------------- Split paths ---------------- */
    std::vector<std::string> paths = explode(dest_field, ';');
    if (index >= paths.size())
    {
        print_and_log("❌ INVALID PATH INDEX %zu (paths=%zu)\n", index,
                      paths.size());
        return false;
    }

    std::string path = trim(paths[index]);

    /* ---------------- Parse hop count ---------------- */
    size_t dot = path.find('.');
    if (dot == std::string::npos)
    {
        print_and_log("❌ MISSING HOP COUNT IN PATH '%s'\n", path.c_str());
        return false;
    }

    hop_count = static_cast<uint8_t>(std::stoi(path.substr(0, dot)));
    std::string hex_blob = path.substr(dot + 1);

    if (hex_blob.length() % 16 != 0)
    {
        print_and_log("❌ INVALID HEX BLOB SIZE '%s'\n", hex_blob.c_str());
        return false;
    }

    /* ---------------- Convert hex to bytes ---------------- */
    size_t total_bytes = hex_blob.length() / 2;
    std::vector<uint8_t> bytes(total_bytes);

    Utility::convert_asc_hex_string_to_bytes(
        bytes.data(), reinterpret_cast<const uint8_t *>(hex_blob.c_str()),
        total_bytes);

    /* ---------------- Extract destination address ---------------- */

    if (hop_count == 0)
    {
        /* Example:
        3CC1F601A3535435
        → A3 53 54 35
        */
        if (total_bytes < 8)
            return false;

        dest_address.insert(dest_address.end(), bytes.begin() + 4,
                            bytes.begin() + 8);
    }
    else
    {
        /* Example:
        3CC1F601A3535435
        3CC1F60100000045
        3CC1F60100000047
        → 00 00 00 45 00 00 00 47
        */
        size_t required_blocks = hop_count;

        if (total_bytes < (required_blocks + 1) * 8)
        {
            print_and_log("❌ INSUFFICIENT PATH DATA\n");
            return false;
        }

        for (size_t b = 1; b <= required_blocks; ++b)
        {
            size_t base = b * 8;
            dest_address.insert(dest_address.end(), bytes.begin() + base + 4,
                                bytes.begin() + base + 8);
        }
    }

    print_and_log("✅ DEST ADDR OK | HOPS=%u BYTES=%zu\n", hop_count,
                  dest_address.size());

    return true;
}

void Client::get_destination_address(uint8_t *buf)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // Parse PMESH command structure
    Pmeshcmdstructure *query_cmd = reinterpret_cast<Pmeshcmdstructure *>(buf);

    if (query_cmd->start_byte == HES_START_BYTE ||
        query_cmd->start_byte == NMS_START_BYTE)
    {
        const uint8_t *destination_mac = nullptr;

        if ((query_cmd->cmd_type == MESH_PING_REQUEST) ||
            (query_cmd->cmd_type == MESH_DATA_QUERY) ||
            (query_cmd->cmd_type == MESH_COMMISSION_PACKET) ||
            (query_cmd->cmd_type == FUOTA_PKT_TYPE))
        {
            this->print_and_log("[COMMAND TYPE] = 0x%02X\n", query_cmd->cmd_type);
            if (query_cmd->no_of_routers == 0x00)
            {
                destination_mac = query_cmd->data;
            }
            else
            {
                destination_mac =
                    query_cmd->data + ((query_cmd->no_of_routers - 1) * 4);
            }

            if (destination_mac != nullptr)
            {
                memcpy(this->src_addr_check_buffer, destination_mac, 4);
                this->need_to_validate_src_addr = true;
                this->print_and_log("[DESTINATION ADDRESS]: ");
                this->print_data_in_hex(this->src_addr_check_buffer, 4);
            }
        }
    }
}

int Client::write_to_client_vector(std::vector<uint8_t> &buff)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    size_t total_written = 0;
    const size_t length = buff.size();

    this->get_destination_address(buff.data());

    // Print the buffer once
    this->print_and_log("[%s] TX: %s : %zu =", this->now_ms().c_str(),
                        this->gateway_id, length);
    this->print_Tx_Rx("[%s] TX: %s : %zu =", this->now_ms().c_str(),
                      this->gateway_id, length);

    for (size_t i = 0; i < length; ++i)
    {
        this->print_and_log(" %02X", buff[i]);
        this->print_Tx_Rx(" %02X", buff[i]);
    }
    this->print_and_log("\n");
    this->print_Tx_Rx("\n");

    while (total_written < length)
    {
        usleep(20000); // 20ms

        ssize_t written = send(this->client_socket, buff.data() + total_written,
                               length - total_written, 0);

        if (written < 0)
        {
            this->print_and_log("Send failed: %s\n", strerror(errno));
            this->gatewayStatus = Status::DISCONNECTED;
            return FAILURE;
        }

        if (written == 0)
        {
            this->print_and_log(
                "Send returned 0 (peer may have closed connection).\n");
            this->gatewayStatus = Status::DISCONNECTED;
            break;
        }

        total_written += static_cast<size_t>(written);
    }
    this->endtime = std::chrono::steady_clock::now() + std::chrono::seconds(this->poll_timeout);
    return SUCCESS;
}

// Utility function to print data in hexadecimal format
void Client::print_data_in_hex(const uint8_t *data, uint32_t length)
{
    for (uint32_t i = 0; i < length; i++)
    {
        this->print_and_log("%02X ", data[i]);
    }
    this->print_and_log("\n");
}

int Client::validate_source_address(uint8_t *buf)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    OtaAtCmdResponse *ota_at_rx_ptr = reinterpret_cast<OtaAtCmdResponse *>(buf);

    if ((ota_at_rx_ptr->packet_type == MESH_COMMISSION_PACKET) ||
        (ota_at_rx_ptr->packet_type == MESH_DATA_QUERY) ||
        (ota_at_rx_ptr->packet_type == MESH_PING_REQUEST) ||
        (ota_at_rx_ptr->packet_type == FUOTA_DATA_QUERY))
    {
        this->print_and_log("RECEVIED PACKET TYPE[0x%02X]\n",
                            ota_at_rx_ptr->packet_type);
        return SUCCESS;
    }

    this->print_and_log("Received source address: ");
    this->print_data_in_hex(ota_at_rx_ptr->node_mac_address, 4);

    // ✅ RELAXED: Accept responses/echoes from FUOTA operations (packet types
    // 0x03, 0x09, 0x0A, 0x11, 0x12) ONLY when in active FUOTA FSM processing - these are valid
    // FUOTA response packets that may not match src_addr_check_buffer exactly
    // 0x09 = FUOTA_DATA_QUERY, 0x0A = FUOTA_RESP_PACKET_TYPE
    // 0x11 = FUOTA_PARENT_CMD, 0x12 = FUOTA_PARENT_RESP
    if ((this->FUOTA_flag == 1 || this->fuota->waiting_for_response) &&
        (ota_at_rx_ptr->packet_type == 0x03 ||
         ota_at_rx_ptr->packet_type == 0x09 ||
         ota_at_rx_ptr->packet_type == 0x04 ||
         ota_at_rx_ptr->packet_type == 0x0A ||
         ota_at_rx_ptr->packet_type == 0x11 ||
         ota_at_rx_ptr->packet_type == 0x12))
    {
        this->print_and_log("FUOTA response packet [0x%02X] accepted (in FUOTA FSM state)\n", ota_at_rx_ptr->packet_type);
        return SUCCESS;
    }

    if (memcmp(ota_at_rx_ptr->node_mac_address, this->src_addr_check_buffer, 4) ==
        0)
    {
        this->print_and_log("Valid source address data received\n");
        return SUCCESS;
    }

    return FAILURE;
}

void Client::Process_ODM_request(uint8_t *buf, size_t length, int request_id,
                                 uint8_t download_data_type)
{
    this->print_and_log("%s START\n", __FUNCTION__);
    this->poll_timeout = 0;

    if (download_data_type >= 5 &&
        download_data_type <= 12) // For ALL TAMPER EVENTS PROFILE
    {
        set_recv_timeout_for_client(DLMS_TAMPER_PROFILE_TIMEOUT);
        this->poll_timeout = DLMS_TAMPER_PROFILE_TIMEOUT;
    }
    else
    {
        this->poll_timeout = DLMS_PROFILE_TIMEOUT;
        set_recv_timeout_for_client(DLMS_PROFILE_TIMEOUT);
    }

    uint16_t dlms_error[] = {0x0002, 0x0003, 0x0004, 0x0009, 0x000B, 0x000C, 0x000E, 0x00FA, 0x00FD, 0x0100, 0x0102, 0x0104};

    const char *COMMAND_TYPES[] = {
        "📋 [NAMEPLATE PROFILE]",           // 0
        "⚡ [INSTANTANEOUS PROFILE]",       // 1
        "💰 [BILLING HISTORY PROFILE]",     // 2
        "📊 [DAILY LOAD PROFILE]",          // 3
        "🧱 [BLOCK LOAD PROFILE]",          // 4
        "🚨 [TAMPER PROFILE]",              // 5
        "🔋 [VOLTAGE EVENT PROFILE]",       // 6
        "🌊 [CURRENT EVENT PROFILE]",       // 7
        "💥 [POWER EVENT PROFILE]",         // 8
        "📋 [TRANSACTIONAL EVENT PROFILE]", // 9
        "❓ [OTHER EVENT PROFILE]",         // 10
        "🔄 [NON-ROLLOVER EVENT PROFILE]",  // 11
        "🎛️ [CONTROL EVENT PROFILE]",       // 12
        "📡 [PING NODE]",                   // 13
        "📶 [PING METER]",                  // 14
        "⏰ [RTC READ]",                    // 15
        "⏰ [RTC WRITE]",                   // 16
        "📈 [DEMAND INTEGRATION READ]",     // 17
        "📈 [DEMAND INTEGRATION WRITE]",    // 18
        "⏱️ [CAPTURE PERIOD READ]",          // 19
        "⏱️ [CAPTURE PERIOD WRITE]",         // 20
        "⚖️ [LOAD LIMIT READ]",              // 21
        "⚖️ [LOAD LIMIT WRITE]",             // 22
        "🔌 [LOAD CONNECTION READ]",        // 23
        "🔌 [LOAD CONNECTION WRITE]",       // 24
        "📅 [ACTION SCHEDULER READ]",       // 25
        "📆 [ACTION SCHEDULER WRITE]",      // 26
        "📡⬆️ [RF FIRMWARE UPGRADE]",        // 27
        "🔧⬆️ [METER FIRMWARE UPGRADE]",     // 28
        "🔍 [METER FIRMWARE VERSION READ]", // 29
        "🔍 [RF FIRMWARE VERSION READ]",    // 30
        "🔄 [MD RESET]",                    // 31
        "❌ [CANCEL ODM - METER DATA]",     // 32
        "❌ [CANCEL ODM - FUOTA]"           // 33
    };
    // Log the start of processing with request id and command
    this->print_and_log(" [RequestID]= %d || [Download data_type]= %s\n",
                        request_id, COMMAND_TYPES[download_data_type]);

    this->pingnode_detail.Time_tx = std::chrono::steady_clock::now();
    tx_page_index = 0;

    if (download_data_type == DATA_TYPE_DLP)
    {
        process_dlp_with_chunking(buf, length, request_id);
        return;
    }

    if (download_data_type == DATA_TYPE_BHP)
    {
        if (buf[length - 2] == 0xFF)
        {
            process_all_BHP(buf, length, request_id);
            return;
        }
    }

    if (download_data_type >= DATA_TYPE_PING_METER && download_data_type <= DATA_TYPE_ACTION_SCHEDULER_WRITE)
    {
        this->ODMState = ClientODMState::OBIS_READ_WRITE;
    }

    /* =========================================================================
     * DB-CACHE FAST PATH  (individual tamper profiles, download_data_type 6-12)
     *
     * build_pmesh_frame() already verified the DB data is fresh and loaded
     * event_current_entries[profile_index] from the cache.  Skip the RF
     * all-tamper metadata command entirely and go straight to data pull.
     * ========================================================================= */
    if (download_data_type >= 6 && download_data_type <= 12 &&
        this->tamper_db_cache_used_)
    {
        this->tamper_db_cache_used_ = false; // consume the flag

        this->print_and_log(
            "⚡ [TAMPER DB CACHE PATH] Skipping RF metadata send, "
            "pulling data directly — RequestID: %d\n",
            request_id);

        uint8_t page_index = 1;
        uint8_t poll_retry = 1;
        uint8_t pmesh_retry = 1;
        uint8_t invalid_resp = 0;
        uint8_t once = true;
        uint8_t dlms_checksum_error_retry = 1;
        uint8_t current_path_index = 0;
        uint8_t max_paths = this->Path_count + 1;

        if (!process_tamper_profile(buf, length, request_id, download_data_type,
                                    page_index, poll_retry, pmesh_retry,
                                    invalid_resp, once, current_path_index,
                                    max_paths, dlms_checksum_error_retry))
        {
            // process_tamper_profile already logged and updated ODM status
            return;
        }

        // Data pull completed successfully
        this->retry = 1;
        this->pingnode_detail.Time_rx = std::chrono::steady_clock::now();
        this->print_and_log("[✅ SUCCESS via DB CACHE] - RequestID: %d\n",
                            request_id);
        handle_success(request_id, download_data_type, buf);
        return;
    }

    // Send the initial ODM packet to the client
    if (write_to_client(buf, length) != SUCCESS)
    {
        // If send fails, log and exit the function
        this->print_and_log("[❌ODM ERROR] Failed to send initial packet - RequestID: %d\n", request_id);
        this->Update_dlms_on_demand_request_status(request_id, FAILED_NO_GW_RESPONSE, 0);
        return;
    }

    if (download_data_type == DATA_TYPE_AT_COMMAND)
    {
        receive_data_and_validate_response();
        return;
    }

    if (length >= 5 && download_data_type > 0x0F)
    {
        this->pp_write_payload_tail =
            (static_cast<uint32_t>(buf[length - 5]) << 24) |
            (static_cast<uint32_t>(buf[length - 4]) << 16) |
            (static_cast<uint32_t>(buf[length - 3]) << 8) |
            static_cast<uint32_t>(buf[length - 2]);
        this->print_and_log("[ODM DEBUG] Last 4 Write bytes : 0x%08X\n",
                            this->pp_write_payload_tail);
    }

    // ========== NEW: Store original command for clean restart ==========
    std::vector<uint8_t> original_command(buf, buf + length);

    uint8_t page_index = 1; // Initialize page index for multi-page data handling
    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t once = true;
    uint8_t invalid_resp = 0;
    uint8_t dlms_retry_reset = 1; // Flag to reset retry count for DLMS_CONNECTION_FAILED responses
    uint8_t buffer[512] = {0};    // Receive buffer for responses
    uint8_t dlms_checksum_error_retry = 1;
    this->retry = 1;
    int rxLen = 0;
    int res = 0;
    int ret = 0;

    uint8_t current_path_index = 0;           // 0 = primary path
    uint8_t max_paths = this->Path_count + 1; // set earlier from command parsing

    // ========== NEW: DLMS error restart counter ==========
    uint8_t dlms_error_retry_count = 1;

    // Start a loop to receive responses and handle multiple pages if needed
    while (1)
    {
        // Check if gateway has disconnected
        if (this->gatewayStatus == Status::DISCONNECTED)
        {
            this->print_and_log("[ODM] Gateway disconnected during request - RequestID: %d, terminating loop\n",
                                request_id);
            this->Update_dlms_on_demand_request_status(request_id, FAILED_NO_GW_RESPONSE, 0);
            return;
        }

        // Wait for and validate incoming response data
        memset(buffer, 0, sizeof(buffer));                                  // Clear receive buffer
        rxLen = this->receive_data1(buffer, sizeof(buffer), this->endtime); // Blocking receive with timeout (-1 = error)
        int poll_timeout = 0;
        if (rxLen < 0)
        {
            poll_timeout = 1;
            this->print_and_log("[ODM ERROR] Receive failed or timed out - RequestID: %d\n",
                                request_id);
        }
        if (rxLen > 0 || poll_timeout) // Valid response received
        {
            if (poll_timeout)
            {
                ret = POLL_TIMEOUT;
            }
            else
            {
                res = this->validate_response_buffer(buf, buffer);
                ret = res;

                if (res == SUCCESS)
                {
                    ret = this->client_received_data(buffer, rxLen); // Parse and validate response
                }
            }
            client_get_time(this->DB_parameter.last_download_time, 2);

            switch (ret)
            {
            case SUCCESS:
                if (download_data_type >= 6 && download_data_type <= 12)
                {
                    if (!this->all_tamper_cmd.empty())
                    {
                        /* -------------------------------------------------
                         * STALE-PATH: we sent the RF all-tamper metadata
                         * command because the DB was >24 h old (or had no
                         * row).  event_current_entries[profile_index] has
                         * just been populated by client_received_data().
                         * Update dlms_all_tamper and the in-memory cache
                         * now so the next ODM request can skip the RF hop.
                         * ------------------------------------------------- */
                        {
                            const uint8_t profile_index =
                                static_cast<uint8_t>(download_data_type - 6);
                            const int fresh_val =
                                static_cast<int>(
                                    this->event_current_entries[profile_index]);

                            this->print_and_log(
                                "[TAMPER STALE RF] profile=%u new current_record=%d"
                                " — updating DB & cache\n",
                                profile_index, fresh_val);

                            this->update_odm_db(DATA_TYPE_ALL_EVENTS);
                        }

                        tx_page_index = 0;
                        page_index = 1;
                        if (!process_tamper_profile(
                                buf, length, request_id, download_data_type, page_index,
                                poll_retry, pmesh_retry, invalid_resp, once,
                                current_path_index, max_paths, dlms_checksum_error_retry))
                            return;
                    }
                }
                this->retry = 1;
                this->pingnode_detail.Time_rx = std::chrono::steady_clock::now();
                this->print_and_log("[✅ SUCCESS] - RequestID: %d\n", request_id);
                if (!handle_success(request_id, download_data_type, buf))
                    continue;
                page_index = 0;
                return;

            case DLMS_SUCCESS:
                this->print_and_log(
                    "[✅ DLMS_SUCCESS] - resending packet, [RequestID] = %d\n",
                    request_id);
                if (!resend_packet(buf, length, request_id))
                {
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    return;
                }
                continue;

            case PMESH_ERROR:
                this->print_and_log(
                    "[❌ PMESH ERROR] :- [RequestID] = %d, [Response Code] = %u\n",
                    request_id, ret);
                if (download_data_type == PING_NODE)
                    Update_Insert_Ping_request(download_data_type, FAILED_PMESH_ERROR);
                else
                {
                    if (pmesh_retry == 3)
                    {
                        this->Update_dlms_on_demand_request_status(request_id,
                                                                   FAILED_PMESH_ERROR, 0);
                        this->print_and_log(
                            "ODM RequestID=%d || [RETRY COUNT] = %d, || [RETURN VALUE] = %d, "
                            "failed with response code: %d\n",
                            request_id, pmesh_retry, ret, FAILED_PMESH_ERROR);
                        return;
                    }
                    pmesh_retry++;
                    if (!resend_packet(buf, length, request_id))
                        return;
                    continue;
                }
                memset(this->src_addr_check_buffer, 0,
                       sizeof(this->src_addr_check_buffer));
                return;

            case TIMEOUT_RECEIVED:
                this->print_and_log("[⏰ TIMEOUT] RequestID=%d | Path=%d | Retry=%d\n",
                                    request_id, current_path_index, this->retry);

                // Retry on same path (max 3)
                if (this->retry < 3)
                {
                    if (once)
                    {
                        this->Update_dlms_on_demand_request_status(request_id,
                                                                   RETRY_IN_PROGRESS, 0);
                        once = false;
                    }

                    this->retry++;

                    if (!resend_packet(buf, length, request_id))
                    {
                        this->Update_dlms_on_demand_request_status(request_id,
                                                                   FAILED_NO_GW_RESPONSE, 0);
                        return;
                    }

                    this->need_to_validate_src_addr = true;
                    continue;
                }

                // Retry exhausted for this path
                this->print_and_log("[⛔ PATH FAILED] PathIndex=%d exhausted retries\n",
                                    current_path_index);
                once = true;
                // Move to next alternate path if available
                if ((current_path_index + 1) < max_paths)
                {
                    current_path_index++;
                    this->retry = 1;

                    if (once)
                    {
                        this->Update_dlms_on_demand_request_status(request_id,
                                                                   RETRY_ALTERNATE_ROUTE, 0);
                        once = false;
                    }

                    std::vector<uint8_t> new_dest;
                    uint8_t new_hop = 0;

                    if (!get_dest_address_by_index(new_dest, new_hop, this->Paths,
                                                   current_path_index))
                    {
                        this->print_and_log("[❌ ROUTE ERROR] Failed to get path index %d\n",
                                            current_path_index);
                        return;
                    }

                    // Reframe ONLY routing portion
                    if (!reframe_pmesh_route(this->last_command_payload, new_dest,
                                             new_hop))
                    {
                        this->print_and_log("[❌ REFRAME ERROR] PathIndex=%d\n",
                                            current_path_index);
                        return;
                    }

                    // Update buf & length
                    buf = this->last_command_payload.data();
                    length = this->last_command_payload.size();

                    this->print_and_log("[🔁 SWITCH PATH] NewPath=%d | Hop=%d | Len=%zu\n",
                                        current_path_index, new_hop, length);

                    if (write_to_client(buf, length) != SUCCESS)
                    {
                        this->Update_dlms_on_demand_request_status(request_id,
                                                                   FAILED_NO_GW_RESPONSE, 0);
                        return;
                    }

                    this->print_and_log(
                        "[➡️ RETRYING ON NEW PATH] RequestID=%d | PathIndex=%d\n",
                        request_id, current_path_index);
                    continue;
                }

                // All paths exhausted
                this->print_and_log(
                    "[❌ RF TIMEOUT] All paths exhausted | RequestID=%d\n", request_id);

                this->Update_dlms_on_demand_request_status(request_id, FAILED_RF_TIMEOUT,
                                                           0);

                this->retry = 1;
                return;

            case DLMS_CONNECTION_FAILED:
                if (dlms_retry_reset)
                {
                    this->retry = 1;
                    this->print_and_log("[Retry Rested]\n");
                    dlms_retry_reset = 0;
                }
                this->print_and_log(
                    "[❌DLMS_CONNECTION_FAILED] - recovering, [RequestID] = %d\n",
                    request_id);
                if (this->retry == 3)
                {
                    if (download_data_type == PING_METER)
                        Update_Insert_Ping_request(download_data_type, DLMS_FAILED);
                    else
                        this->Update_dlms_on_demand_request_status(request_id, DLMS_FAILED, 0);
                    this->print_and_log(
                        "ODM RequestID=%d || [RETRY COUNT] = %d, || [RETURN VALUE] = %d, "
                        "failed with response code: %d\n",
                        request_id, this->retry, ret, FAILED_RF_TIMEOUT);
                    this->retry = 1;
                    return;
                }
                if (!handle_connection_failed(request_id))
                    return;
                continue;

            case PAGE_INDEX_MISMATCH:
                this->print_and_log(
                    "[❌PAGE_INDEX_MISMATCH] - recovering, [RequestID] = %d\n",
                    request_id);

                handle_page_index_mismatch(request_id);
                if (!resend_packet(buf, length, request_id))
                    return;
                continue;

            // ==================== MODIFIED DLMS_ERROR CASE ====================
            case DLMS_ERROR:
            {
                int16_t dlms_error_code =
                    (this->client_rx_buffer[25] << 8) | this->client_rx_buffer[26];

                this->print_and_log("[⭕ DLMS_ERROR] [REQ_ID] = %d, [Code] = 0x%04X\n",
                                    request_id, dlms_error_code);

                // Check if error code is in the retry‑eligible list
                bool error_in_list = false;
                for (uint16_t code : dlms_error)
                {
                    if (code == dlms_error_code)
                    {
                        error_in_list = true;
                        break;
                    }
                }

                if (!error_in_list)
                {
                    // Not retryable – update status and exit immediately
                    this->Update_dlms_on_demand_request_status(request_id, DLMS_ERROR,
                                                               dlms_error_code);
                    memset(this->src_addr_check_buffer, 0,
                           sizeof(this->src_addr_check_buffer));
                    return;
                }

                this->print_and_log("[🔄 DLMS_ERROR RESTART] Retry %d/3, RequestID=%d\n",
                                    dlms_error_retry_count, request_id);
                // Error is in the list – retry up to 3 times
                if (dlms_error_retry_count >= 3)
                {
                    this->print_and_log("[❌ DLMS_ERROR] Retry limit exceeded, RequestID=%d\n",
                                        request_id);
                    this->Update_dlms_on_demand_request_status(request_id, DLMS_ERROR,
                                                               dlms_error_code);
                    memset(this->src_addr_check_buffer, 0,
                           sizeof(this->src_addr_check_buffer));
                    return;
                }

                dlms_error_retry_count++;

                // Reset all flags to restart the profile pull from the beginning
                page_index = 1;
                poll_retry = 1;
                pmesh_retry = 1;
                invalid_resp = 0;
                once = true;
                dlms_retry_reset = 1;
                dlms_checksum_error_retry = 1;
                this->retry = 1;
                tx_page_index = 0;
                current_path_index = 0; // Go back to primary path
                // Resend the **original** command (not a reframed version)
                if (write_to_client(original_command.data(), original_command.size()) != SUCCESS)
                {
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    return;
                }
                // Reset buf and length to the original command so that subsequent
                // retries/path switches work with the correct base payload
                buf = original_command.data();
                length = original_command.size();
                continue;
            }
                // ==================================================================

            case POLL_TIMEOUT:
                if (download_data_type == PING_NODE)
                {
                    this->print_and_log("[⏰POLL_TIMEOUT] - PING_NODE failed , [RequestID] "
                                        "= %d, Response Code: %u\n",
                                        request_id, ret);
                    Update_Insert_Ping_request(download_data_type, FAILED_NO_GW_RESPONSE);
                    return;
                }

                if (poll_retry < 3)
                {
                    this->print_and_log("[%s][⏰POLL_TIMEOUT] - retrying, [RequestID] = "
                                        "%d, [RETRY COUNT] = %d, Response Code: %u\n",
                                        this->DB_parameter.last_download_time.c_str(),
                                        request_id, poll_retry, ret);
                    poll_retry++;
                    if (!resend_packet(buf, length, request_id))
                    {
                        this->Update_dlms_on_demand_request_status(request_id,
                                                                   FAILED_NO_GW_RESPONSE, 0);
                        return;
                    }
                    continue;
                }

                this->print_and_log("[%s][⏰POLL_TIMEOUT] - retrying, [RequestID] = %d, "
                                    "[RETRY COUNT] = %d, Response Code: %u\n",
                                    this->DB_parameter.last_download_time.c_str(),
                                    request_id, poll_retry, ret);
                if (!invalid_resp)
                {
                    this->print_and_log("[INVALID RESPONSE FLAG] = %d\n", invalid_resp);
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    this->print_and_log("❌Gateway didn't respond with response\n");
                    this->gatewayStatus = Status::DISCONNECTED;
                }
                this->Update_dlms_on_demand_request_status(request_id,
                                                           FAILED_COMMAND_IN_PROGRESS, 0);
                memset(this->src_addr_check_buffer, 0,
                       sizeof(this->src_addr_check_buffer));
                return;

            case SUCCES_NEXT_PAGE:
                tx_page_index++;
                this->retry = 1;
                poll_retry = 1;
                this->print_and_log("[✅ SUCCES_NEXT_PAGE] - moving to next page (%d), "
                                    "[RequestID] = %d\n",
                                    page_index, request_id);
                if (!handle_next_page(buf, length, request_id, download_data_type,
                                      page_index))
                {
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    return;
                }
                continue;

            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = 1;
                this->need_to_validate_src_addr = true;
                this->print_and_log("[ℹ️ ODM INFO] Waiting for valid response or command "
                                    "completion - [RequestID] = %d\n",
                                    request_id);
                // Continue waiting if response invalid or command still in progress
                continue;

            case DLMS_CHECKSUM_ERROR:
                this->print_and_log("[❌ DLMS_CHECKSUM_ERROR] - recalculating and "
                                    "retrying, [RequestID] = %d\n",
                                    request_id);
                dlms_checksum_error_retry++;
                // Recalculate DLMS checksum (skip PMESH header)
                recalculate_dlms_checksum(buf, length);

                // Log corrected frame (first few + checksum)
                this->print_and_log("[ODM DEBUG] Corrected frame: ");
                for (size_t i = 0; i < 20 && i < length; ++i)
                {
                    this->print_and_log("%02X ", buf[i]);
                }
                this->print_and_log("... <checksum=0x%02X>\n", buf[length - 1]);

                // Resend corrected packet
                if (write_to_client(buf, length) != SUCCESS)
                {
                    this->print_and_log("[ODM ERROR] Failed to resend corrected packet - "
                                        "[RequestID] = %d\n",
                                        request_id);
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    memset(this->src_addr_check_buffer, 0,
                           sizeof(this->src_addr_check_buffer));
                    return;
                }
                if (dlms_checksum_error_retry > 3)
                {
                    this->Update_dlms_on_demand_request_status(request_id, FAILED_DLMS_CHECKSUM_ERROR, 0);
                    return;
                }

                this->print_and_log("[ODM INFO] Checksum fixed and packet resent - "
                                    "awaiting response, RequestID: %d\n",
                                    request_id);
                continue; // Wait for new response

            default:
                break;
            }
        }
    }
}

bool Client::handle_dlms_error_260(uint8_t *original_buf, size_t original_len)
{
    this->print_and_log("[RECOVERY] DLMS error 260 – starting recovery\n");

    // ---------- Parse PMESH header from original_buf ----------
    if (original_len < 13)
    {
        this->print_and_log("[RECOVERY ERROR] Original buffer too short to parse PMESH header\n");
        return false;
    }

    uint8_t pan_id[4];
    memcpy(pan_id, &original_buf[3], 4);
    uint8_t src_addr[4];
    memcpy(src_addr, &original_buf[7], 4);
    uint16_t hop_count = original_buf[12];

    size_t dest_len = (hop_count == 0 || hop_count == 1) ? 4 : 4 * hop_count;
    if (original_len < 13 + dest_len)
    {
        this->print_and_log("[RECOVERY ERROR] Original buffer too short for destination address\n");
        return false;
    }
    const uint8_t *dest_addr = &original_buf[13];

    // ---------- Build soft reset command ----------
    std::vector<uint8_t> special;
    special.reserve(15 + dest_len);
    special.push_back(0x2E);
    special.push_back(0x00); // length placeholder
    special.push_back(0x03); // packet type = soft reset
    special.insert(special.end(), pan_id, pan_id + 4);
    special.insert(special.end(), src_addr, src_addr + 4);
    special.push_back(static_cast<uint8_t>(hop_count >> 8));
    special.push_back(static_cast<uint8_t>(hop_count & 0xFF));
    special.insert(special.end(), dest_addr, dest_addr + dest_len);
    special.push_back(0x01);
    special.push_back(0x01);

    size_t total_len = special.size();
    special[1] = static_cast<uint8_t>(total_len - 1);

    // ---------- Send soft reset ----------
    if (write_to_client(special.data(), special.size()) != SUCCESS)
    {
        this->print_and_log("[RECOVERY ERROR] Failed to send soft reset command\n");
        return false;
    }

    // ---------- Wait for successful response to soft reset ----------
    uint8_t rx_buffer[512];
    this->poll_timeout = DLMS_PROFILE_TIMEOUT; // Set a shorter timeout for the reset response
    int retry = 0;
    int poll_retry = 0;
    int polltimeout = 0;
    int res = 0;
    while (true)
    {
        memset(rx_buffer, 0, sizeof(rx_buffer));
        int rxLen = this->receive_data1(rx_buffer, sizeof(rx_buffer), this->endtime);
        if (rxLen <= 0)
        {
            polltimeout = 1;
            this->print_and_log("[RECOVERY] Timeout waiting for soft reset response\n");
        }
        if (polltimeout)
        {
            res = POLL_TIMEOUT;
            polltimeout = 0;
        }
        else
        {
            res = this->validate_response_buffer(special.data(), rx_buffer);
            if (res == SUCCESS)
            {
                res = this->client_received_data(rx_buffer, rxLen);
            }
        }
        switch (res)
        {
        case SUCCESS:
        {
            this->print_and_log("[RECOVERY] Soft reset successful\n");
            this->poll_timeout = DLMS_PROFILE_TIMEOUT; // Restore original timeout
            this->print_and_log("[RECOVERY] Waiting 12 seconds for meter to stabilise after reset...\n");
            // ---------- Wait 12 seconds for meter to stabilise ----------
            std::this_thread::sleep_for(std::chrono::seconds(12));
            return true;
        }

        case POLL_TIMEOUT:
            this->print_and_log("[RECOVERY] POLL_TIMEOUT waiting for soft reset response, [RETRY COUNT] %d\n", ++poll_retry);
            if (poll_retry < 3)
            {
                if (write_to_client(special.data(), special.size()) != SUCCESS)
                {
                    this->print_and_log("[RECOVERY ERROR] Failed to send soft reset command\n");
                    return false;
                }
            }
            else
            {
                this->print_and_log("[RECOVERY] Soft reset failed after %d retries\n", poll_retry);
                return false;
            }
            break;
        case TIMEOUT_RECEIVED:
            this->print_and_log("[RECOVERY] TIMEOUT_RECEIVED waiting for soft reset response, retry %d\n", ++retry);
            if (retry < 3)
            {
                retry++;
                if (write_to_client(special.data(), special.size()) != SUCCESS)
                {
                    this->print_and_log("[RECOVERY ERROR] Failed to send soft reset command\n");
                    return false;
                }
            }
            else
            {
                this->print_and_log("[RECOVERY] Soft reset failed after %d retries\n", retry);
                return false;
            }

            break;
        case INVALID_RESPONSE:
            this->print_and_log("[RECOVERY] [INVALID RESPONSE]\n");
            continue;
        default:
            this->print_and_log("[RECOVERY] Received invalid response to soft reset, retrying\n");
            break;
        }
    }

    return true;
}

// ---------------------------------------------------------------------------
// is_within_24h — returns true when ts (YYYY-MM-DD HH:MM:SS[.mmm]) is < 24 h
// old relative to the current wall-clock time.
// ---------------------------------------------------------------------------
bool Client::is_within_24h(const std::string &ts)
{
    if (ts.size() < 19)
        return false;

    std::tm t{};
    if (sscanf(ts.c_str(), "%d-%d-%d %d:%d:%d",
               &t.tm_year, &t.tm_mon, &t.tm_mday,
               &t.tm_hour, &t.tm_min, &t.tm_sec) != 6)
        return false;

    t.tm_year -= 1900;
    t.tm_mon -= 1;
    t.tm_isdst = -1;

    time_t stored = mktime(&t);
    if (stored == static_cast<time_t>(-1))
        return false;

    return (time(nullptr) - stored) < 86400; // 24 h = 86400 s
}

bool Client::fetch_tamper_profile_from_db()
{
    char qbuf[1024] = {0};
    snprintf(qbuf, sizeof(qbuf),
             "SELECT voltage_current_record, current_current_record, "
             "power_current_record, transaction_current_record, "
             "other_current_record,non_roll_over_current_record, "
             "control_current_record, "
             "voltage_no_of_records, current_no_of_records, "
             "power_no_of_records, transaction_no_of_records, "
             "other_no_of_records, non_roll_over_no_of_records, "
             "control_no_of_records, last_download_time "
             "FROM dlms_all_tamper "
             "WHERE meter_mac_address='%s' AND gateway_id='%s' "
             "ORDER BY sl_no DESC LIMIT 1",
             this->DB_parameter.meter_mac_address.c_str(),
             this->DB_parameter.gateway_id.c_str());

    if (this->execute_query(qbuf) != SUCCESS)
    {
        this->print_and_log("[TAMPER CACHE] ❌ DB query failed\n");
        this->tamper_cache_.loaded = false;
        return false;
    }

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
    {
        this->print_and_log("[TAMPER CACHE] ❌ mysql_store_result failed\n");
        this->tamper_cache_.loaded = false;
        return false;
    }

    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row)
    {
        mysql_free_result(res);
        this->print_and_log("[TAMPER CACHE] No row for meter=%s gw=%s\n",
                            this->DB_parameter.meter_mac_address.c_str(),
                            this->DB_parameter.gateway_id.c_str());
        this->tamper_cache_.loaded = false;
        return false;
    }

    this->tamper_cache_.meter_mac = this->DB_parameter.meter_mac_address;
    this->tamper_cache_.gateway_id = this->DB_parameter.gateway_id;

    for (int i = 0; i < 7; i++)
        this->tamper_cache_.current_record[i] = row[i] ? atoi(row[i]) : 0;

    for (int i = 0; i < 7; i++)
        this->tamper_cache_.no_of_records[i] = row[7 + i] ? atoi(row[7 + i]) : 0;

    this->tamper_cache_.last_download_time = row[14] ? row[14] : "";
    this->tamper_cache_.loaded = true;

    mysql_free_result(res);

    this->print_and_log(
        "[TAMPER CACHE] Loaded — cur: V=%d C=%d P=%d T=%d NR=%d O=%d CTRL=%d | "
        "total: V=%d C=%d P=%d T=%d NR=%d O=%d CTRL=%d | ts='%s'\n",
        this->tamper_cache_.current_record[0], this->tamper_cache_.current_record[1],
        this->tamper_cache_.current_record[2], this->tamper_cache_.current_record[3],
        this->tamper_cache_.current_record[4], this->tamper_cache_.current_record[5],
        this->tamper_cache_.current_record[6],
        this->tamper_cache_.no_of_records[0], this->tamper_cache_.no_of_records[1],
        this->tamper_cache_.no_of_records[2], this->tamper_cache_.no_of_records[3],
        this->tamper_cache_.no_of_records[4], this->tamper_cache_.no_of_records[5],
        this->tamper_cache_.no_of_records[6],
        this->tamper_cache_.last_download_time.c_str());
    return true;
}

// void Client::update_tamper_current_record_in_db(uint8_t profile_index,
//                                                 int new_current_record)
// {
//     static const char *const COL_NAMES[7] = {
//         "voltage_current_record",
//         "current_current_record",
//         "power_current_record",
//         "transaction_current_record",
//         "non_roll_over_current_record",
//         "other_current_record",
//         "control_current_record"};

//     if (profile_index >= 7)
//     {
//         this->print_and_log("[TAMPER CACHE] ❌ Invalid profile_index=%u\n",
//                             profile_index);
//         return;
//     }

//     char qbuf[512] = {0};
//     snprintf(qbuf, sizeof(qbuf),
//              "UPDATE dlms_all_tamper SET %s=%d, last_download_time='%s' "
//              "WHERE meter_mac_address='%s' AND gateway_id='%s' "
//              "ORDER BY sl_no DESC LIMIT 1",
//              COL_NAMES[profile_index], new_current_record,
//              this->DB_parameter.last_download_time.c_str(),
//              this->DB_parameter.meter_mac_address.c_str(),
//              this->DB_parameter.gateway_id.c_str());

//     if (this->execute_query(qbuf) == SUCCESS)
//     {
//         this->print_and_log(
//             "[TAMPER CACHE] ✅ DB updated: profile=%u %s=%d\n",
//             profile_index, COL_NAMES[profile_index], new_current_record);
//     }
//     else
//     {
//         this->print_and_log(
//             "[TAMPER CACHE] ❌ DB update failed for profile=%u\n",
//             profile_index);
//     }

//     if (this->tamper_cache_.loaded &&
//         this->tamper_cache_.meter_mac == this->DB_parameter.meter_mac_address &&
//         this->tamper_cache_.gateway_id == this->DB_parameter.gateway_id)
//     {
//         this->tamper_cache_.current_record[profile_index] = new_current_record;
//         this->tamper_cache_.last_download_time =
//             this->DB_parameter.last_download_time;

//         this->print_and_log(
//             "[TAMPER CACHE] In-memory cache synced: profile=%u → %d\n",
//             profile_index, new_current_record);
//     }
// }

// =============================================================================

bool Client::process_tamper_profile(uint8_t *&buf, size_t &length,
                                    int request_id, uint8_t download_data_type,
                                    uint8_t &page_index, uint8_t &poll_retry,
                                    uint8_t &pmesh_retry, uint8_t &invalid_resp,
                                    uint8_t &once, uint8_t &current_path_index,
                                    uint8_t max_paths,
                                    uint8_t &dlms_checksum_error_retry)
{
    size_t cmd_len = this->all_tamper_cmd.length() / 2;

    std::vector<uint8_t> cmd_bytes(cmd_len);

    Utility::convert_asc_hex_string_to_bytes(
        cmd_bytes.data(), (uint8_t *)this->all_tamper_cmd.c_str(),
        static_cast<uint32_t>(cmd_len));
    uint16_t total_entries;
    if (this->No_of_tamp_records == 0xFF)
    {
        total_entries = this->event_current_entries[download_data_type - 6];
        this->print_and_log("ALL TAMPER REQUEST\n");
    }
    else
    {
        total_entries = this->No_of_tamp_records;
        this->print_and_log("INDIVIDUAL TAMPER REQUEST\n");
    }

    this->print_and_log("TOTAL NO OF RECORDS = 0X%02X\n", total_entries);

    uint16_t remaining = total_entries;
    uint16_t start_index = 1;
    uint8_t tx_count = 0;

    if (remaining == 0)
    {
        this->print_and_log("No records to process, exiting\n");
        this->Update_dlms_on_demand_request_status(request_id,
                                                   SUCCESS_STATUS, 296);
        return false;
    }

    while (remaining != 0)
    {

        if (tx_count > 0 && remaining == 0)
        {
            this->print_and_log("All records processed, exiting loop\n");
            break;
        }
        tx_count++;

        this->print_and_log(
            "REMAINING RECORDS Decimal = %d || Hex = 0X%02X\n", remaining, remaining);
        tx_page_index = 0;
        page_index = 1;
        uint8_t chunk_size;

        if (remaining > 10)
            chunk_size = 10; // max chunk size is 20 records as per meter's response limit
        else
            chunk_size = remaining; // last chunk will be exact remaining count

        cmd_bytes[cmd_len - 5] = (start_index >> 8) & 0xFF;
        cmd_bytes[cmd_len - 4] = start_index & 0xFF;
        cmd_bytes[cmd_len - 2] = chunk_size;

        recalculate_dlms_checksum(cmd_bytes.data(), cmd_bytes.size());

        this->last_command_payload = cmd_bytes;
        buf = this->last_command_payload.data();
        length = this->last_command_payload.size();

        if (write_to_client(buf, length) != SUCCESS)
        {
            this->print_and_log("[DEBUG] write_to_client failed (split case)\n");
            this->Update_dlms_on_demand_request_status(request_id,
                                                       FAILED_NO_GW_RESPONSE, 0);
            return false;
        }
        while (1)
        {
            int ret = receive_data_and_validate_response();

            uint8_t break_loop = 0;

            /* ================= RESPONSE HANDLING ================= */
            switch (ret)
            {
            case SUCCESS:
            {
                remaining -= chunk_size;
                start_index += chunk_size;
                break_loop = 1;
                break;
            }
            case TIMEOUT_RECEIVED:
            {
                if (this->retry < 3)
                {
                    if (once)
                    {
                        Update_dlms_on_demand_request_status(request_id, RETRY_IN_PROGRESS,
                                                             0);
                        once = false;
                    }

                    this->retry++;
                    this->need_to_validate_src_addr = true;
                    if (!resend_packet(buf, length, request_id))
                    {
                        this->print_and_log(
                            "[DEBUG] resend_packet failed after TIMEOUT retry\n");
                        this->Update_dlms_on_demand_request_status(request_id,
                                                                   FAILED_NO_GW_RESPONSE, 0);
                        return false;
                    }

                    continue;
                }

                if ((current_path_index + 1) < max_paths)
                {
                    current_path_index++;
                    this->retry = 1;

                    std::vector<uint8_t> new_dest;
                    uint8_t new_hop = 0;

                    if (!get_dest_address_by_index(new_dest, new_hop, this->Paths,
                                                   current_path_index))
                    {
                        this->print_and_log("[DEBUG] get_dest_address_by_index failed\n");
                        return false;
                    }

                    if (!reframe_pmesh_route(this->last_command_payload, new_dest,
                                             new_hop))
                    {
                        this->print_and_log("[DEBUG] reframe_pmesh_route failed\n");
                        return false;
                    }

                    buf = this->last_command_payload.data();
                    length = this->last_command_payload.size();

                    if (write_to_client(buf, length) != SUCCESS)
                    {
                        this->print_and_log(
                            "[DEBUG] write_to_client failed (alternate path)\n");
                        this->Update_dlms_on_demand_request_status(request_id,
                                                                   FAILED_NO_GW_RESPONSE, 0);
                        return false;
                    }

                    continue;
                }

                Update_dlms_on_demand_request_status(request_id, FAILED_RF_TIMEOUT, 0);

                this->print_and_log("[DEBUG] Max TIMEOUT retries & paths exhausted\n");
                return false;
            }
            case DLMS_ERROR:
            {
                int16_t dlms_error_code =
                    (this->client_rx_buffer[25] << 8) | this->client_rx_buffer[26];

                Update_dlms_on_demand_request_status(request_id, SUCCESS_STATUS,
                                                     dlms_error_code);

                this->print_and_log("[DEBUG] DLMS_ERROR received from meter\n");
                return false;
            }
            case SUCCES_NEXT_PAGE:
            {
                tx_page_index++;
                this->retry = 1;
                poll_retry = 1;

                if (!handle_next_page(buf, length, request_id, download_data_type,
                                      page_index))
                {
                    this->print_and_log("[DEBUG] handle_next_page failed\n");
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    return false;
                }

                continue;
            }
            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
            {
                invalid_resp = 1;
                this->need_to_validate_src_addr = true;
                continue;
            }
            case DLMS_CHECKSUM_ERROR:
            {
                dlms_checksum_error_retry++;

                recalculate_dlms_checksum(buf, length);

                if (write_to_client(buf, length) != SUCCESS)
                {
                    this->print_and_log(
                        "[DEBUG] write_to_client failed after checksum recalculation\n");
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    return false;
                }

                if (dlms_checksum_error_retry > 3)
                {
                    Update_dlms_on_demand_request_status(request_id, DLMS_FAILED, 0);

                    this->print_and_log("[DEBUG] DLMS checksum retry exceeded limit\n");
                    return false;
                }

                continue;
            }
            case DLMS_SUCCESS:
            {
                if (!resend_packet(buf, length, request_id))
                {
                    this->print_and_log(
                        "[DEBUG] resend_packet failed after DLMS_SUCCESS\n");
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    return false;
                }
                continue;
            }
            case PMESH_ERROR:
            {
                if (pmesh_retry == 3)
                {
                    Update_dlms_on_demand_request_status(request_id, FAILED_PMESH_ERROR,
                                                         0);

                    this->print_and_log("[DEBUG] PMESH retry limit reached\n");
                    return false;
                }

                pmesh_retry++;

                if (!resend_packet(buf, length, request_id))
                {
                    this->print_and_log(
                        "[DEBUG] resend_packet failed after PMESH_ERROR\n");
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    return false;
                }

                continue;
            }
            case DLMS_CONNECTION_FAILED:
            {
                if (this->retry == 3)
                {
                    Update_dlms_on_demand_request_status(request_id, DLMS_FAILED, 0);

                    this->print_and_log("[DEBUG] DLMS connection retry limit reached\n");
                    return false;
                }

                if (!handle_connection_failed(request_id))
                {
                    this->print_and_log(
                        "[DEBUG] handle_connection_failed returned false\n");
                    return false;
                }

                continue;
            }
            case PAGE_INDEX_MISMATCH:
            {

                this->print_and_log(
                    "[❌PAGE_INDEX_MISMATCH] - recovering, [RequestID] = %d\n",
                    request_id);
                if (this->retry == 3)
                {
                    if (download_data_type == PING_METER)
                        Update_Insert_Ping_request(download_data_type, PAGE_INDEXMISMATCH);
                    else
                        this->Update_dlms_on_demand_request_status(request_id, PAGE_INDEXMISMATCH, 0);
                    this->print_and_log(
                        "ODM RequestID=%d || [RETRY COUNT] = %d, || [RETURN VALUE] = %d, "
                        "failed with response code: %d\n",
                        request_id, this->retry, ret, FAILED_RF_TIMEOUT);
                    this->retry = 1;
                    return false;
                }
                handle_page_index_mismatch(request_id);
                if (!resend_packet(buf, length, request_id))
                    return false;
                continue;
            }
            case POLL_TIMEOUT:
            {
                this->print_and_log("[%s][⏰POLL_TIMEOUT] - retrying, [RequestID] = %d, [RETRY COUNT] = %d, Response Code: %u\n", this->DB_parameter.last_download_time.c_str(), request_id, poll_retry, ret);
                if (poll_retry < 3)
                {
                    poll_retry++;

                    if (!resend_packet(buf, length, request_id))
                    {
                        this->print_and_log(
                            "[DEBUG] resend_packet failed during POLL retry\n");
                        this->Update_dlms_on_demand_request_status(request_id,
                                                                   FAILED_NO_GW_RESPONSE, 0);
                        return false;
                    }

                    continue;
                }

                if (!invalid_resp)
                {
                    this->print_and_log("[INVALID RESPONSE FLAG] = %d\n", invalid_resp);
                    this->print_and_log("❌Gateway didn't respond with response\n");
                    this->gatewayStatus = Status::DISCONNECTED;
                    Update_dlms_on_demand_request_status(request_id, FAILED_NO_GW_RESPONSE,
                                                         0);
                }

                Update_dlms_on_demand_request_status(request_id, FAILED_COMMAND_IN_PROGRESS,
                                                     0);

                this->print_and_log("[DEBUG] POLL retry limit reached\n");
                return false;
            }
            default:
                break;
            }
            if (break_loop)
                break;
        }
    }

    this->all_tamper_cmd.clear();
    return true;
}

void Client::recalculate_dlms_checksum(uint8_t *buf, size_t total_length)
{
    if (total_length < 18)
    { // Need at least 17 bytes PMESH + 1 DLMS byte
        this->print_and_log(
            "[DLMS] Buffer too short for checksum recalc: %zu bytes\n",
            total_length);
        return;
    }
    size_t DLMS_START;
    uint8_t hop_count = buf[12]; // hop count
    if (hop_count == 0 || hop_count == 1)
        DLMS_START =
            0x11; // After 17-byte PMESH header(if it is for gateway or 1st hop)
    else
        DLMS_START =
            17 + ((hop_count - 1) * 4); // For hop count greater than 1(because
                                        // PMESH header size increases with hop )

    if (buf[DLMS_START] != 0x2B)
    {
        this->print_and_log(
            "[DLMS] Invalid DLMS start byte at %zu: 0x%02X (expected 0x2B)\n",
            DLMS_START, buf[DLMS_START]);
        return;
    }

    // Sum DLMS payload bytes (from 0x2B to before checksum)
    uint32_t sum = 0;
    for (size_t i = DLMS_START; i < total_length - 1; ++i)
    {
        sum += buf[i];
    }

    uint8_t checksum = static_cast<uint8_t>(sum & 0xFF); // LSB of sum
    buf[total_length - 1] = checksum;                    // Overwrite final checksum byte

    this->print_and_log("[DLMS] Recalculated checksum = 0x%02X\n", checksum);
}

int Client::log_dlms_data_type(uint8_t data_type, uint8_t *offset,
                               uint8_t *data_offset, uint8_t *field_length,
                               const uint8_t *data)
{
    // Determine data length and data offset based on the DLMS data type
    switch (data_type)
    {
    case DLMS_DATA_TYPE_NONE:
        // No data present for this type
        break;

    case DLMS_DATA_TYPE_ARRAY:
        // Variable length array data, requires special handling elsewhere
        *data_offset = 3;  // Data starts 3 bytes after offset
        *field_length = 0; // Length determined by array parsing
        break;

    case DLMS_DATA_TYPE_STRUCTURE:
        // Composite record structure, requires parsing of sub-elements
        break;

    case DLMS_DATA_TYPE_BIT_STRING:
        // Packed bits, variable length bitstring
        break;

    case DLMS_DATA_TYPE_OCTET_STRING:
        // Octet string (raw byte array)
        // Length byte is located 3 bytes after offset
        *field_length = data[*offset + 3];
        // Data starts 4 bytes after offset (type + length fields)
        *data_offset = 4;
        break;

    case DLMS_DATA_TYPE_STRING:
        // ASCII string type
        // Length byte is located 3 bytes after offset
        *field_length = data[*offset + 3];
        // Data starts 4 bytes after offset (type + length fields)
        *data_offset = 4;
        break;

    case DLMS_DATA_TYPE_STRING_UTF8:
        // UTF-8 encoded string
        break;

    case DLMS_DATA_TYPE_BINARY_CODED_DECIMAL:
        // Binary coded decimal format
        break;

    case DLMS_DATA_TYPE_BOOLEAN: // Boolean type (true/false), typically 1 byte
    case DLMS_DATA_TYPE_INT8:
    case DLMS_DATA_TYPE_UINT8:
        // 8-bit unsigned integer has fixed length of 1 byte
        *field_length = 1;
        // Data starts 3 bytes after offset
        *data_offset = 3;
        break;

    case DLMS_DATA_TYPE_UINT16:
    case DLMS_DATA_TYPE_INT16:
        // 16-bit unsigned integer has fixed length of 2 bytes
        *field_length = 2;
        // Data starts 3 bytes after offset
        *data_offset = 3;
        break;

    case DLMS_DATA_TYPE_COMPACT_ARRAY:
        // Compact array type, special handling required
        break;

    case DLMS_DATA_TYPE_UINT64:
    case DLMS_DATA_TYPE_INT64:
        // 64-bit unsigned integer
        *field_length = 8;
        // Data starts 3 bytes after offset
        *data_offset = 3;
        break;

    case DLMS_DATA_TYPE_ENUM:
        // Enumerated integer value
        *field_length = 1;
        // Data starts 3 bytes after offset
        *data_offset = 3;
        break;

    case DLMS_DATA_TYPE_FLOAT32:
        // 32-bit IEEE Floating Point
        break;

    case DLMS_DATA_TYPE_FLOAT64:
        // 64-bit IEEE Floating Point
        break;
    case DLMS_DATA_TYPE_UINT32:
    case DLMS_DATA_TYPE_INT32:
    case DLMS_DATA_TYPE_DATETIME:
        *field_length = 4;
        *data_offset = 3;
        break;
    case DLMS_DATA_TYPE_DATE:
        // Date object type
        break;

    case DLMS_DATA_TYPE_TIME:
        // Time object type
        break;

    case DLMS_DATA_TYPE_DELTA_INT8:
        // 8-bit signed delta value
        break;

    case DLMS_DATA_TYPE_DELTA_INT16:
        // 16-bit signed delta value
        break;

    case DLMS_DATA_TYPE_DELTA_INT32:
        // 32-bit signed delta value
        break;

    case DLMS_DATA_TYPE_DELTA_UINT8:
        // 8-bit unsigned delta value
        break;

    case DLMS_DATA_TYPE_DELTA_UINT16:
        // 16-bit unsigned delta value
        break;

    case DLMS_DATA_TYPE_DELTA_UINT32:
        // 32-bit unsigned delta value
        break;

    case DLMS_DATA_TYPE_BYREF:
        // Reference by address or pointer, rarely used
        break;

    default:
        // Unknown or unsupported data type
        return UNKNOWN_DATA_TYPE;
    }

    // Successful determination of data length and offset
    return 0;
}

// Helper function to resend packet, returns false on failure to resend
bool Client::resend_packet(uint8_t *buf, size_t length, int request_id)
{
    if (write_to_client(buf, length) != SUCCESS)
    {
        this->print_and_log("Failed to send ODM packet for RequestID=%d .\n",
                            request_id);
        return false;
    }
    return true;
}

// Handle next page logic, returns false on failure
bool Client::handle_next_page(uint8_t *buf, size_t &length, int request_id,
                              uint8_t download_data_type, uint8_t &page_index)
{
    uint8_t hop_count = buf[12];
    const uint8_t offset = (hop_count == 0) ? 19 : 19 + ((hop_count - 1) * 4);
    switch (download_data_type)
    {
    case CMD_ID_NP_PROFILE:
    case CMD_ID_IP_PROFILE:
    {
        // Update page index and checksum for standard profiles
        this->print_and_log("[PAGE_INDEX] = %d\n", page_index);
        uint8_t checksum = buf[length - 1] + 1;
        buf[offset] = page_index;
        buf[length - 1] = checksum;

        this->last_command_payload.assign(buf, buf + length);

        if (!resend_packet(buf, length, request_id))
        {
            return false;
        }
        page_index++;
        break;
    }

    case CMD_ID_BH_PROFILE:
    {
        if (page_index == 1)
        {
            // First page: Overwrite last 18 bytes with 8-byte DLP sequence
            size_t start = length - 13;
            length = (length - 13) + 8; // Update length parameter
            buf[1] = length - 1;
            memset(buf + start, 0, 13);
            if (download_data_type == 2) // For BHP
            {
                uint8_t next_page_dlp[] = {0x2B, 0x07, 0x01, 0x0E,
                                           0x02, 0x00, 0x00, 0x43};
                memcpy(buf + start, next_page_dlp, sizeof(next_page_dlp));
            }
            this->last_command_payload.assign(buf, buf + length);
            if (!resend_packet(buf, length, request_id))
            {
                return false;
            }
            page_index++;
        }
        else
        {
            // Subsequent pages: Standard page index + checksum update
            this->print_and_log("[PAGE_INDEX] = %d\n", page_index);
            uint8_t checksum = buf[length - 1] + 1;
            buf[offset] = page_index;
            buf[length - 1] = checksum;
            this->last_command_payload.assign(buf, buf + length);
            if (!resend_packet(buf, length, request_id))
            {
                return false;
            }
            page_index++;
        }
        break;
    }

    case CMD_ID_DLP_PROFILE: // Daily Load Profile special handling
    case CMD_ID_BLP_PROFILE:
    {
        if (page_index == 1)
        {
            // First page: Overwrite last 18 bytes with 8-byte DLP sequence
            size_t start = length - 18;
            length = (length - 18) + 8; // Update length parameter
            buf[1] = length - 1;
            memset(buf + start, 0, 18);
            if (download_data_type == 3) // For DLP
            {
                uint8_t next_page_dlp[] = {0x2B, 0x07, 0x01, 0x0E,
                                           0x03, 0x00, 0x00, 0x44};
                memcpy(buf + start, next_page_dlp, sizeof(next_page_dlp));
            }
            else if (download_data_type == 4) // For BLP
            {
                uint8_t next_page_dlp[] = {0x2B, 0x07, 0x01, 0x0E,
                                           0x04, 0x00, 0x00, 0x45};
                memcpy(buf + start, next_page_dlp, sizeof(next_page_dlp));
            }
            this->last_command_payload.assign(buf, buf + length);
            if (!resend_packet(buf, length, request_id))
            {
                return false;
            }
            page_index++;
        }
        else
        {
            this->print_and_log("[PAGE_INDEX] = %d\n", page_index);
            // Subsequent pages: Standard page index + checksum update
            uint8_t checksum = buf[length - 1] + 1;
            buf[offset] = page_index;
            buf[length - 1] = checksum;

            this->last_command_payload.assign(buf, buf + length);
            if (!resend_packet(buf, length, request_id))
            {
                return false;
            }
            page_index++;
        }
        break;
    }
    case CMD_ID_ALL_EVENTS:
    {
        // Subsequent pages: Standard page index + checksum update
        this->print_and_log("[PAGE_INDEX] = %d\n", page_index);
        uint8_t checksum = buf[length - 1] + 1;
        buf[offset] = page_index;
        buf[length - 1] = checksum;
        this->last_command_payload.assign(buf, buf + length);
        if (!resend_packet(buf, length, request_id))
        {
            return false;
        }
        page_index++;
        break;
    }

    default:
    {
        // Subsequent pages: Standard page index + checksum update

        if (download_data_type >= 6 && download_data_type <= 12 && buf[offset + 3] != 0x00)
        {
            if (page_index == 1)
            {
                this->print_and_log("[DEBUG] First page successful, processing next page\n");
                // Reduce total length by 5
                length -= 5;

                // Update frame length field (Assuming buf[1] holds length-1)
                buf[1] = length - 1;

                buf[offset] = page_index;
                buf[offset - 1] = 0x07; // DLMS length

                /* ===== Recalculate DLMS checksum ===== */
                recalculate_dlms_checksum(buf, length);
            }
            else
            {
                this->print_and_log("[DEBUG] Moving to next page (%d)\n", page_index);
                uint8_t checksum = buf[length - 1] + 1;
                buf[offset] = page_index;
                buf[length - 1] = checksum;
            }
        }
        else
        {
            this->print_and_log("[PAGE_INDEX] = %d\n", page_index);
            uint8_t checksum = buf[length - 1] + 1;
            buf[offset] = page_index;
            buf[length - 1] = checksum;
        }
        this->last_command_payload.assign(buf, buf + length);
        if (!resend_packet(buf, length, request_id))
        {
            return false;
        }
        page_index++;
        break;
    }
    }
    return true;
}

// Handles DLMS connection failure with retries, returns false on failure
bool Client::handle_connection_failed(int request_id)
{
    uint8_t DLMS_Enable[8] = {0x2B, 0x07, 0x00, 0x00, 0x00, 0x02, 0x01, 0x35};
    this->Pmesh_header.insert(this->Pmesh_header.end(), DLMS_Enable,
                              DLMS_Enable + 8);

    // Update length byte (index 1) - total bytes after cmd+length
    size_t total_len = this->Pmesh_header.size() - 1;
    this->Pmesh_header[1] = static_cast<uint8_t>(total_len);
    if (write_to_client(this->Pmesh_header.data(), this->Pmesh_header.size()) !=
        SUCCESS)
    {
        this->print_and_log("Failed to send ODM packet for RequestID=%d .\n",
                            request_id);
        this->Update_dlms_on_demand_request_status(request_id,
                                                   FAILED_NO_GW_RESPONSE, 0);
        return false;
    }
    while (this->retry < 3)
    {
        int ret = receive_data_and_validate_response();
        switch (ret)
        {
        case DLMS_SUCCESS:
        {
            this->retry = 1;
            return true;
        }
        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
            continue;
        case TIMEOUT_RECEIVED:
        case POLL_TIMEOUT:
            this->retry++;
            if (this->retry < 3)
            {
                if (write_to_client(this->Pmesh_header.data(), this->Pmesh_header.size()) !=
                    SUCCESS)
                {
                    this->print_and_log("Failed to send ODM packet for RequestID=%d .\n",
                                        request_id);
                    this->Update_dlms_on_demand_request_status(request_id,
                                                               FAILED_NO_GW_RESPONSE, 0);
                    return false;
                }
            }
            break;
        default:
            break;
        }
    }
    this->Update_dlms_on_demand_request_status(request_id, DLMS_FAILED, 0);
    this->print_and_log("ODM RequestID=%d ,failed with response code: 01 %d\n",
                        request_id, DLMS_CONNECTION_FAILED);
    return false;
}

bool Client::handle_page_index_mismatch(int request_id)
{
    std::vector<uint8_t> tx_header = this->Pmesh_header; // local copy
    uint8_t Free_queue[3] = {0x01, 0x1E, 0x04};

    tx_header.insert(tx_header.end(), Free_queue, Free_queue + 3);

    // Update length byte if your protocol expects total bytes after length field
    if (tx_header.size() > 1)
    {
        tx_header[1] = static_cast<uint8_t>(tx_header.size() - 1);
    }

    // If command type is at index 2, set it here
    if (tx_header.size() > 2)
    {
        tx_header[2] = 0x03;
    }

    int try_count = 0;

    if (write_to_client(tx_header.data(), tx_header.size()) != SUCCESS)
    {
        this->print_and_log("Failed to send ODM packet for RequestID=%d.\n", request_id);
        if (ODM_Flag) // Because this function is only called in initial connection activity, so only update status for ODM request
        {
            this->Update_dlms_on_demand_request_status(request_id, FAILED_NO_GW_RESPONSE, 0);
        }
        return false;
    }

    while (try_count < 3)
    {

        this->Pmesh_packet_type = 0x03;

        int ret = receive_data_and_validate_response();
        this->Pmesh_packet_type = 0;
        switch (ret)
        {
        case RF_BUFFER_FREE_SUCCESS:
        {
            return true;
        }
        case INVALID_RESPONSE:
        case COMMAND_IN_PROGRESS:
            this->need_to_validate_src_addr = true;
            continue;
        case TIMEOUT_RECEIVED:
        case POLL_TIMEOUT:
            ++try_count;
            if (try_count < 3)
            {
                if (write_to_client(tx_header.data(), tx_header.size()) != SUCCESS)
                {
                    if (ODM_Flag)
                    {
                        this->print_and_log("Failed to send ODM packet for RequestID=%d.\n", request_id);

                        this->Update_dlms_on_demand_request_status(request_id, FAILED_NO_GW_RESPONSE, 0);
                    }
                    return false;
                }
            }
            break;
        default:
            break;
        }
    }
    if (ODM_Flag)
    {
        this->Update_dlms_on_demand_request_status(request_id, RF_BUF_FREE_FAILED, 0);
        this->print_and_log("ODM RequestID=%d failed with response code: 01 %d\n",
                            request_id, INVALID_RESPONSE);
    }
    return false;
}

bool Client::validate_response_frame(uint8_t *buf)
{
    if (buf[20] == 0x0E)
    {
        if (this->client_rx_buffer[22] != buf[21])
            return false;
        if (buf[21] == 0x08 && this->client_rx_buffer[23] != buf[22])
            return false;
    }
    else if (buf[20] == 0x0F)
    {
        if (this->client_rx_buffer[23] != buf[22] &&
            this->client_rx_buffer[22] != buf[21])
            return false;
    }
    return true;
}

// Helper function to handle SUCCESS case
bool Client::handle_success(int request_id, uint8_t download_data_type,
                            uint8_t *buf)
{
    this->print_and_log("SUCCESS received for REQ_ID=%d.\n", request_id);

    // Update last download time
    client_get_time(this->DB_parameter.last_download_time,
                    2); // YYYY-MM-DD HH:MM:SS.mmm

    this->DB_parameter.status = static_cast<uint8_t>(SUCCESS_STATUS);
    this->DB_parameter.push_alaram = 2; // PULL
    // **CALL SEPARATE DB FUNCTION** - handles all cases efficiently
    this->print_and_log("[Download Data_Type] = %d\n", download_data_type);
    if (download_data_type >= 6 && download_data_type <= 12)
    {
        this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                                   SUCCESS_STATUS, 1);
        return true;
    }
    bool result = this->update_odm_db(download_data_type);

    // **CLEAR AFTER DB UPDATE**
    this->DB_parameter = DBparameters();

    return result;
}

/*
 * Extracts DLMS value based on data type from the response buffer
 */
DLMSValue Client::extract_dlms_value(uint8_t data_type, const uint8_t *data,
                                     uint8_t field_len)
{
    DLMSValue value;
    value.type = static_cast<DLMSDataType>(data_type);

    switch (data_type)
    {
    case DLMS_DATA_TYPE_BOOLEAN:
    case DLMS_DATA_TYPE_ENUM:
        value.setBool(data[0] != 0);
        break;
    case DLMS_DATA_TYPE_INT8:
        value.setInt8(static_cast<int8_t>(data[0]));
        break;
    case DLMS_DATA_TYPE_UINT8:
        value.setUint8(data[0]);
        break;
    case DLMS_DATA_TYPE_INT16:
        value.setInt16(static_cast<int16_t>((data[0] << 8) | data[1]));
        break;
    case DLMS_DATA_TYPE_UINT16:
        value.setUint16((data[0] << 8) | data[1]);
        break;
    case DLMS_DATA_TYPE_INT32:
        value.setInt32(static_cast<int32_t>((data[0] << 24) | (data[1] << 16) |
                                            (data[2] << 8) | data[3]));
        break;
    case DLMS_DATA_TYPE_UINT32:
    case DLMS_DATA_TYPE_DATETIME:
    {
        if (data_type == DLMS_DATA_TYPE_UINT32)
            value.setUint32((data[0] << 24) | (data[1] << 16) | (data[2] << 8) |
                            data[3]);
        else if (data_type == DLMS_DATA_TYPE_DATETIME)
        {
            uint32_t raw_ts =
                (data[0] << 24) | (data[1] << 16) | (data[2] << 8) | data[3];
            raw_ts -= SECONDS_5H30M; // Adjust for timezone offset
            value.setString(format_timestamp(raw_ts));
        }
        break;
    }
    case DLMS_DATA_TYPE_FLOAT32:
    {
        float f;
        memcpy(&f, data, 4);
        value.setFloat32(f);
    }
    break;
    case DLMS_DATA_TYPE_FLOAT64:
    {
        double d;
        memcpy(&d, data, 8);
        value.setFloat64(d);
    }
    break;
    case DLMS_DATA_TYPE_OCTET_STRING:
        value.setOctetString(std::vector<uint8_t>(data, data + field_len));
        break;
    case DLMS_DATA_TYPE_STRING:
        value.setString(std::string((char *)data, field_len));
        break;
    default:
        // For unknown types, store as octet string
        value.setOctetString(std::vector<uint8_t>(data, data + field_len));
        break;
    }

    return value;
}

/*
 * Parses Nameplate Profile DLMS records from incoming response.
 * Extracts fields by record index, converts raw bytes to strings or numeric
 * types, pushes to name_plate struct members, and logs parsed values.
 */
int Client::parse_nameplate_profile(const uint8_t *data, size_t length)
{
    uint8_t offset = 9;              // Starting offset of records in DLMS payload
    uint8_t total_records = data[8]; // Number of records

    this->print_and_log("=== Parsing %u Nameplate Profile records ===\n",
                        total_records);

    for (uint8_t i = 0; i < total_records; i++)
    {
        if (offset >= length)
            break;
        // Extract record metadata fields
        uint8_t data_index = data[offset];
        uint8_t dlms_status = data[offset + 1];
        uint8_t dlms_data_type = data[offset + 2];
        if (dlms_data_type == 0x86)
        {
            this->print_and_log(
                "DLMS_DATA_TYPE_NONE found, skipping record at index %u\n",
                data_index);
            return FAILURE;
        }

        uint8_t field_len = 0;
        uint8_t data_off = 0;

        // Parse data type and determine data offset and length
        log_dlms_data_type(dlms_data_type, &offset, &data_off, &field_len, data);

        // Log record metadata for debugging
        this->print_and_log(
            "[DLMS Data Index: 0x%02X | Status: %d | Type: 0x%02X | Length: %d] \n",
            data_index, dlms_status, dlms_data_type, field_len);

        DLMSValue value =
            extract_dlms_value(dlms_data_type, data + offset + data_off, field_len);
        if (dlms_data_type != DLMS_DATA_TYPE_NONE)
        {
            this->name_plate.data[data_index].push_back(value);
        }

        // Advance offset by total size of this record
        offset += (data_off + field_len);
    }
    return SUCCESS;
}
// Parses Instantaneous Profile records: similar logic extracting and storing
// data
void Client::parse_instantaneous_profile(const uint8_t *data, size_t length)
{
    uint8_t offset = 9;
    uint8_t record_count = data[8];

    this->print_and_log("=== Parsing %u Instantaneous Profile records ===\n",
                        record_count);

    for (uint8_t i = 0; i < record_count; i++)
    {
        if (offset >= length)
            break;
        uint8_t data_index = data[offset];
        uint8_t dlms_status = data[offset + 1];
        uint8_t dlms_data_type = data[offset + 2];

        uint8_t field_len = 0;
        uint8_t data_off = 0;
        log_dlms_data_type(dlms_data_type, &offset, &data_off, &field_len, data);

        // Log the parsed value
        this->print_and_log(
            "[DLMS Data Index: 0x%02X | Status: %d | Type: 0x%02X | Length: %d]\n",
            data_index, dlms_status, dlms_data_type, field_len);

        DLMSValue value =
            extract_dlms_value(dlms_data_type, data + offset + data_off, field_len);
        if (dlms_data_type != DLMS_DATA_TYPE_NONE)
        {
            this->IP.data[data_index].push_back(value);
        }

        offset += (data_off + field_len);
    }
}

// Parses Daily Load Profile records
void Client::parse_daily_load_profile(const uint8_t *data, size_t length)
{
    // Skip fixed header (8 bytes), read record count from byte 8
    uint8_t offset = 9;             // Start after DLMS header + record_count
    uint8_t record_count = data[8]; // Number of records in this page

    this->print_and_log("=== Parsing %u Daily Load Profile records ===\n",
                        record_count);

    // Process each record in the response
    for (uint8_t i = 0; i < record_count; i++)
    {
        if (offset >= length)
            break;
        // DLMS Record Structure:
        // [data_index(1B)] [status(1B)] [data_type(1B)] [data_length(1B)]
        // [actual_data]
        uint8_t data_index = data[offset];      // Field ID (0=Date, 1=kWh Export, etc.)
        uint8_t dlms_status = data[offset + 1]; // DLMS field status
        uint8_t dlms_data_type =
            data[offset + 2]; // DLMS data type (uint32=0x06, etc.)

        // Parse variable-length field using DLMS data type decoder
        uint8_t field_len = 0; // Actual data length in bytes
        uint8_t data_off = 0;  // Offset to actual data (after length specifier)
        log_dlms_data_type(dlms_data_type, &offset, &data_off, &field_len, data);

        // Log the parsed value
        this->print_and_log(
            "[DLMS Data Index: 0x%02X | Status: %d | Type: 0x%02X | Length: %d] \n",
            data_index, dlms_status, dlms_data_type, field_len);

        // Dispatch to appropriate field parser based on data_index
        DLMSValue value =
            extract_dlms_value(dlms_data_type, data + offset + data_off, field_len);
        if (dlms_data_type != DLMS_DATA_TYPE_NONE)
        {
            this->DLP.data[data_index].push_back(value);
        }

        // Advance offset to next record (skip parsed field completely)
        offset += (data_off + field_len);
    }

    this->print_and_log("=== Parsed %u DLP records successfully ===\n",
                        record_count);
}

// Parses Block Load Profile records
void Client::parse_block_load_profile(const uint8_t *data, size_t length)
{
    uint8_t offset = 9;             // Starting offset of records in DLMS payload
    uint8_t record_count = data[8]; // Number of records from header

    this->print_and_log("=== Parsing %u Block Load Profile records ===\n",
                        record_count);

    for (uint8_t i = 0; i < record_count; i++)
    {
        if (offset >= length)
            break;
        // Extract record metadata fields
        uint8_t data_index = data[offset];
        uint8_t dlms_status = data[offset + 1];
        uint8_t dlms_data_type = data[offset + 2];

        uint8_t field_len = 0;
        uint8_t data_off = 0;

        // Parse data type and determine data offset and length
        log_dlms_data_type(dlms_data_type, &offset, &data_off, &field_len, data);

        // Log the parsed value
        this->print_and_log(
            "[DLMS Data Index: 0x%02X | Status: %d | Type: 0x%02X | Length: %d] \n",
            data_index, dlms_status, dlms_data_type, field_len);

        // Store extracted data into corresponding BLP member using index
        DLMSValue value =
            extract_dlms_value(dlms_data_type, data + offset + data_off, field_len);
        if (dlms_data_type != DLMS_DATA_TYPE_NONE)
        {
            this->BLP.data[data_index].push_back(value);
        }

        // Advance offset by total size of this record
        offset += (data_off + field_len);
    }

    this->print_and_log("=== Parsed %u BLP records successfully ===\n",
                        record_count);
}

//====================================================================================================================
// Parses Billing History Profile records from DLMS/COSEM response
//====================================================================================================================
// Parses Billing History Profile records
void Client::parse_billing_history_profile(const uint8_t *data, size_t length)
{
    // Skip fixed header (8 bytes), read record count from byte 8
    uint8_t offset = 9;             // Start after DLMS header + record_count
    uint8_t record_count = data[8]; // Number of billing records

    this->print_and_log("=== Parsing %u Billing History Profile records ===\n",
                        record_count);

    for (uint8_t i = 0; i < record_count; i++)
    {
        if (offset >= length)
            break;
        // DLMS Record Structure: [data_index(1B)] [status(1B)] [data_type(1B)]
        // [data]
        uint8_t data_index = data[offset];         // Field ID (0x00-0x1A = 27 fields)
        uint8_t dlms_status = data[offset + 1];    // DLMS field status
        uint8_t dlms_data_type = data[offset + 2]; // DLMS data type

        // Parse variable-length field using DLMS data type decoder
        uint8_t field_len = 0; // Actual data length
        uint8_t data_off = 0;  // Offset to actual data
        log_dlms_data_type(dlms_data_type, &offset, &data_off, &field_len, data);

        // Log the parsed value
        this->print_and_log(
            "[DLMS Data Index: 0x%02X | Status: %d | Type: 0x%02X | Length: %d] \n",
            data_index, dlms_status, dlms_data_type, field_len);

        // Dispatch to ALL 27 billing profile fields (0x00-0x1A)
        DLMSValue value =
            extract_dlms_value(dlms_data_type, data + offset + data_off, field_len);
        if (dlms_data_type != DLMS_DATA_TYPE_NONE)
        {
            this->BH.data[data_index].push_back(value);
        }

        // Advance to next record
        offset += (data_off + field_len);
    }

    this->print_and_log(
        "=== Parsed %u Billing History records successfully ===\n", record_count);
}
void Client::parse_Events_profile(const uint8_t *data, size_t length)
{

    uint8_t offset = 9;             // Starting offset of records in DLMS payload
    uint8_t record_count = data[8]; // Number of records from header
    uint8_t event_type = data[6];   // Event type selector (00-07)
    bool print_flag = true;

    // for DB insert related variables
    char query_buf[MAX_QUERY_BUFFER] = {0};
    uint8_t err_code = 1;
    uint8_t tamper_type_index;

    client_get_time(this->DB_parameter.last_download_time, 2);
    uint16_t no_of_index;
    if (this->stateInfo.targetState == ClientTargetState::PULL)
    {
        this->print_and_log("[PULL ACTIVITY]\n");
        no_of_index = this->event_no_of_index[event_type - 1];
    }
    else
    {
        this->print_and_log("[ODM ACTIVITY]\n");
        no_of_index = this->event_no_of_index[this->tamper_download_type - 6];
    }

    this->print_and_log("NO OF INDEX = [%d]\n", no_of_index);

    for (uint8_t i = 0; i < record_count; i++)
    {
        if (offset >= length)
            break;
        // Extract record metadata fields
        uint8_t data_index = data[offset];
        uint8_t dlms_status = data[offset + 1];
        uint8_t dlms_data_type = data[offset + 2];

        this->index_count++;

        this->print_and_log("INDEX COUNT = %d\n", this->index_count);

        uint8_t field_len = 0;
        uint8_t data_off = 0;
        if (print_flag)
            this->print_and_log("[DATA_INDEX] = %d\n", data_index);
        // Parse data type and determine data offset and length
        log_dlms_data_type(dlms_data_type, &offset, &data_off, &field_len, data);

        // Handle data based on event type and data_index
        switch (event_type)
        {
        case EVENT_ALL: // Event Indexes Summary (Metadata before actual records)
        {
            print_flag = false;

            if (print_flag)
            {
                this->print_and_log("=== EVENT INDEXES SUMMARY ===\n");
            }

            // Each EventDataIndex starts here (16 bytes each):
            // 00 = Index | 00 07 = Records | 00 00 00 00 = Capture period | 01 = Sort
            // | 00 00 00 12 = Current | 00 00 00 46 = Max
            uint8_t base = 9 + (i * 16);
            uint8_t event_index = data[base];
            this->event_data.data[event_index].resize(6);
            this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_INDEX].setUint8(
                event_index);

            uint16_t no_of_records = (data[base + 1] << 8) | data[base + 2];
            this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_NO_OF_RECORDS]
                .setUint16(no_of_records);

            uint32_t capture_period = (data[base + 3] << 24) |
                                      (data[base + 4] << 16) | (data[base + 5] << 8) |
                                      data[base + 6];
            this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_CAPTURE_PERIOD]
                .setUint32(capture_period);

            uint8_t sort_method = data[base + 7];
            this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_SORT_METHOD]
                .setUint8(sort_method);

            uint32_t current_entries = (data[base + 8] << 24) |
                                       (data[base + 9] << 16) |
                                       (data[base + 10] << 8) | data[base + 11];
            this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_CURRENT_ENTRIES]
                .setUint32(current_entries);

            uint32_t max_records = (data[base + 12] << 24) | (data[base + 13] << 16) |
                                   (data[base + 14] << 8) | data[base + 15];
            this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_MAX_RECORDS]
                .setUint32(max_records);

            // Log each event index summary
            const char *event_names[] = {"Voltage", "Current", "Power",
                                         "Transactional", "Other", "Non-Rollover",
                                         "Control Event"};
            const char *event_name =
                (event_index < 7) ? event_names[event_index] : "Unknown";

            // ✅ STORE IN CLASS VARIABLE
            this->event_current_entries[event_index] = data[base + 11];
            this->event_no_of_index[event_index] = data[base + 2];
            this->print_and_log("Index %d [%s Event]: Records=%u, Period=%u, Current "
                                "Record=%u, Max Record=%u\n",
                                event_index, event_name, no_of_records,
                                capture_period, current_entries, max_records);
            break;
        }

        case EVENT_VOLTAGE: // VoltageEvent
        {
            DLMSValue value = extract_dlms_value(dlms_data_type,
                                                 data + offset + data_off, field_len);
            if (dlms_data_type != DLMS_DATA_TYPE_NONE)
            {
                this->voltage_event.data[data_index].push_back(value);
            }
            this->print_and_log("[VOLTAGE EVENT - Data Index %d] = %s\n", data_index,
                                value.to_string().c_str());
            break;
        }

        case EVENT_CURRENT: // CurrentEvent
        {
            DLMSValue value = extract_dlms_value(dlms_data_type,
                                                 data + offset + data_off, field_len);
            if (dlms_data_type != DLMS_DATA_TYPE_NONE)
            {
                this->current_event.data[data_index].push_back(value);
            }
            this->print_and_log("[CURRENT EVENT - Data Index %d] = %s\n", data_index,
                                value.to_string().c_str());
            break;
        }

        case EVENT_POWER: // PowerEvent
        {
            DLMSValue value = extract_dlms_value(dlms_data_type,
                                                 data + offset + data_off, field_len);
            if (dlms_data_type != DLMS_DATA_TYPE_NONE)
            {
                this->power_event.data[data_index].push_back(value);
            }
            this->print_and_log("[POWER EVENT - Data Index %d] = %s\n", data_index,
                                value.to_string().c_str());
            break;
        }

        case EVENT_TRANSACTIONAL: // TransactionalEvent
        {
            DLMSValue value = extract_dlms_value(dlms_data_type,
                                                 data + offset + data_off, field_len);
            if (dlms_data_type != DLMS_DATA_TYPE_NONE)
            {
                this->transaction_event.data[data_index].push_back(value);
            }
            this->print_and_log("[TRANSACTIONAL EVENT - Data Index %d] = %s\n",
                                data_index, value.to_string().c_str());
            break;
        }

        case EVENT_OTHER: // OtherEvent
        {
            DLMSValue value = extract_dlms_value(dlms_data_type,
                                                 data + offset + data_off, field_len);
            if (dlms_data_type != DLMS_DATA_TYPE_NONE)
            {
                this->other_event.data[data_index].push_back(value);
            }
            this->print_and_log("[OTHER EVENT - Data Index %d] = %s\n", data_index,
                                value.to_string().c_str());
            break;
        }

        case EVENT_NON_ROLL_OVER: // NonRollOverEvent
        {
            DLMSValue value = extract_dlms_value(dlms_data_type,
                                                 data + offset + data_off, field_len);
            if (dlms_data_type != DLMS_DATA_TYPE_NONE)
            {
                this->non_roll_over_event.data[data_index].push_back(value);
            }
            this->print_and_log("[NON ROLLOVER EVENT - Data Index %d] = %s\n",
                                data_index, value.to_string().c_str());
            break;
        }

        case EVENT_CONTROL: // ControlEvent
        {
            DLMSValue value = extract_dlms_value(dlms_data_type,
                                                 data + offset + data_off, field_len);
            if (dlms_data_type != DLMS_DATA_TYPE_NONE)
            {
                this->control_event.data[data_index].push_back(value);
            }
            this->print_and_log("[CONTROL EVENT - Data Index %d] = %s\n", data_index,
                                value.to_string().c_str());
            break;
        }

        default:
            this->print_and_log("Unknown Event Type: %d, Data Index: %d\n",
                                event_type, data_index);
            break;
        }

        // Log record metadata for debugging
        if (print_flag)
            this->print_and_log("[EVENT TYPE: %d | DLMS Data Index: %d | Status: %d "
                                "| Type: 0x%02X | Length: %d]\n",
                                event_type, data_index, dlms_status, dlms_data_type,
                                field_len);

        // Advance offset by total size of current record
        offset += (data_off + field_len);

        if (event_type == EVENT_ALL)
            continue;

        if (no_of_index == this->index_count)
        {
            this->print_and_log("INSIDE SWITCH\n");
            this->index_count = 0;
            switch (this->tamper_download_type)
            {

            case DATA_TYPE_VOLTAGE_EVENTS:
            {
                this->validate_voltage_event_for_db();
                tamper_type_index = 1;
                this->print_and_log("Voltage Event Profile\n");

                // Debug prints for VOLTAGE_EVENTS
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] meter_mac_address: %s\n",
                                    this->DB_parameter.meter_mac_address.c_str());
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] meter_serial_number: %s\n",
                                    this->DB_parameter.meter_serial_no.c_str());
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] date_time_of_event: %s\n",
                                    this->voltage_event.data[EVENT_DATA_INDEX_RTC]
                                        .back()
                                        .getAsString()
                                        .c_str());
                this->print_and_log(
                    "[DEBUG VOLTAGE_EVENTS] event_code: %u\n",
                    static_cast<unsigned>(
                        this->voltage_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] current: %.2f\n",
                                    this->voltage_event.data[EVENT_DATA_INDEX_CURRENT]
                                        .back()
                                        .getAsFloat(0.01f));
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] voltage: %.2f\n",
                                    this->voltage_event.data[EVENT_DATA_INDEX_VOLTAGE]
                                        .back()
                                        .getAsFloat(0.01f));
                this->print_and_log(
                    "[DEBUG VOLTAGE_EVENTS] power_factor: %.2f\n",
                    this->voltage_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR]
                        .back()
                        .getAsFloat(0.001f));
                this->print_and_log(
                    "[DEBUG VOLTAGE_EVENTS] cumulative_kwh: %.2f\n",
                    this->voltage_event
                        .data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH]
                        .back()
                        .getAsFloat(0.001f));
                this->print_and_log(
                    "[DEBUG VOLTAGE_EVENTS] cumulative_tamper_count: %u\n",
                    static_cast<unsigned>(
                        this->voltage_event
                            .data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] last_download_time: %s\n",
                                    this->DB_parameter.last_download_time.c_str());
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] request_id: %zu\n",
                                    this->DB_parameter.req_id);
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] push_alaram: %d\n",
                                    this->DB_parameter.push_alaram);
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] error_code: %d\n",
                                    err_code);
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] tamper_type_index: %u\n",
                                    tamper_type_index);
                this->print_and_log("[DEBUG VOLTAGE_EVENTS] gateway_id: %s\n",
                                    this->gateway_id);

                snprintf(
                    query_buf, sizeof(query_buf),
                    "INSERT INTO voltage_tamper_data("
                    "meter_mac_address,meter_serial_number,date_time_of_event,event_"
                    "code,"
                    "current,"
                    "voltage,power_factor,cumulative_kwh,cumulative_tamper_count,"
                    "last_download_time,request_id,push_alaram,error_code,tamper_type_"
                    "index,gateway_id) "
                    "VALUES('%s','%s','%s',%u,%.2f,%.2f,%.2f,%.2f,%u,'%s',%zu,%d,%d,%"
                    "u,'%s')",

                    this->DB_parameter.meter_mac_address.c_str(),
                    this->DB_parameter.meter_serial_no.c_str(),
                    this->voltage_event.data[EVENT_DATA_INDEX_RTC]
                        .back()
                        .getAsString()
                        .c_str(),
                    static_cast<unsigned>(
                        this->voltage_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)),

                    this->voltage_event.data[EVENT_DATA_INDEX_CURRENT]
                        .back()
                        .getAsFloat(0.01f),
                    this->voltage_event.data[EVENT_DATA_INDEX_VOLTAGE]
                        .back()
                        .getAsFloat(0.01f),
                    this->voltage_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR]
                        .back()
                        .getAsFloat(0.001f),
                    this->voltage_event
                        .data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH]
                        .back()
                        .getAsFloat(0.001f),
                    static_cast<unsigned>(
                        this->voltage_event
                            .data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT]
                            .back()
                            .getAsFloat(1.0)),

                    this->DB_parameter.last_download_time.c_str(),
                    this->DB_parameter.req_id, this->DB_parameter.push_alaram, err_code,
                    tamper_type_index, this->gateway_id);
                break;
            }
            case DATA_TYPE_CURRENT_EVENTS:
            {
                this->validate_current_event_for_db();
                tamper_type_index = 2;
                this->print_and_log("Current Event Profile\n");

                // Debug prints for CURRENT_EVENTS
                this->print_and_log("[DEBUG CURRENT_EVENTS] meter_mac_address: %s\n",
                                    this->DB_parameter.meter_mac_address.c_str());
                this->print_and_log("[DEBUG CURRENT_EVENTS] meter_serial_number: %s\n",
                                    this->DB_parameter.meter_serial_no.c_str());
                this->print_and_log("[DEBUG CURRENT_EVENTS] date_time_of_event: %s\n",
                                    this->current_event.data[EVENT_DATA_INDEX_RTC]
                                        .back()
                                        .getAsString()
                                        .c_str());
                this->print_and_log(
                    "[DEBUG CURRENT_EVENTS] event_code: %u\n",
                    static_cast<unsigned>(
                        this->current_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log("[DEBUG CURRENT_EVENTS] current: %.2f\n",
                                    this->current_event.data[EVENT_DATA_INDEX_CURRENT]
                                        .back()
                                        .getAsFloat(0.01f));
                this->print_and_log("[DEBUG CURRENT_EVENTS] voltage: %.2f\n",
                                    this->current_event.data[EVENT_DATA_INDEX_VOLTAGE]
                                        .back()
                                        .getAsFloat(0.01f));
                this->print_and_log(
                    "[DEBUG CURRENT_EVENTS] power_factor: %.2f\n",
                    this->current_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR]
                        .back()
                        .getAsFloat(0.001f));
                this->print_and_log(
                    "[DEBUG CURRENT_EVENTS] cumulative_kwh: %.2f\n",
                    this->current_event
                        .data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH]
                        .back()
                        .getAsFloat(0.001f));
                this->print_and_log(
                    "[DEBUG CURRENT_EVENTS] cumulative_tamper_count: %u\n",
                    static_cast<unsigned>(
                        this->current_event
                            .data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log("[DEBUG CURRENT_EVENTS] last_download_time: %s\n",
                                    this->DB_parameter.last_download_time.c_str());
                this->print_and_log("[DEBUG CURRENT_EVENTS] request_id: %zu\n",
                                    this->DB_parameter.req_id);
                this->print_and_log("[DEBUG CURRENT_EVENTS] push_alaram: %d\n",
                                    this->DB_parameter.push_alaram);
                this->print_and_log("[DEBUG CURRENT_EVENTS] error_code: %d\n",
                                    err_code);
                this->print_and_log("[DEBUG CURRENT_EVENTS] tamper_type_index: %u\n",
                                    tamper_type_index);
                this->print_and_log("[DEBUG CURRENT_EVENTS] gateway_id: %s\n",
                                    this->gateway_id);

                snprintf(
                    query_buf, sizeof(query_buf),
                    "INSERT INTO current_tamper_data("
                    "meter_mac_address,meter_serial_number,date_time_of_event,event_"
                    "code,"
                    "current,"
                    "voltage,power_factor,cumulative_kwh,cumulative_tamper_count,"
                    "last_download_time,request_id,push_alaram,error_code,tamper_type_"
                    "index,gateway_id) "
                    "VALUES('%s','%s','%s',%u,%.2f,%.2f,%.2f,%.2f,%u,'%s',%zu,%d,%d,%"
                    "u,'%s')",

                    this->DB_parameter.meter_mac_address.c_str(),
                    this->DB_parameter.meter_serial_no.c_str(),
                    this->current_event.data[EVENT_DATA_INDEX_RTC]
                        .back()
                        .getAsString()
                        .c_str(),
                    static_cast<unsigned>(
                        this->current_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)),

                    this->current_event.data[EVENT_DATA_INDEX_CURRENT]
                        .back()
                        .getAsFloat(0.01f),
                    this->current_event.data[EVENT_DATA_INDEX_VOLTAGE]
                        .back()
                        .getAsFloat(0.01f),
                    this->current_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR]
                        .back()
                        .getAsFloat(0.001f),
                    this->current_event
                        .data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH]
                        .back()
                        .getAsFloat(0.001f),
                    static_cast<unsigned>(
                        this->current_event
                            .data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT]
                            .back()
                            .getAsFloat(1.0)),

                    this->DB_parameter.last_download_time.c_str(),
                    this->DB_parameter.req_id, this->DB_parameter.push_alaram, err_code,
                    tamper_type_index, this->gateway_id);

                break;
            }
            case DATA_TYPE_POWER_EVENTS:
            {
                this->validate_power_event_for_db();
                tamper_type_index = 3;
                this->print_and_log("Power Event Profile\n");

                // Debug prints for POWER_EVENTS
                this->print_and_log("[DEBUG POWER_EVENTS] meter_mac_address: %s\n",
                                    this->DB_parameter.meter_mac_address.c_str());
                this->print_and_log("[DEBUG POWER_EVENTS] meter_serial_number: %s\n",
                                    this->DB_parameter.meter_serial_no.c_str());
                this->print_and_log("[DEBUG POWER_EVENTS] date_time_of_event: %s\n",
                                    this->power_event.data[EVENT_DATA_INDEX_RTC]
                                        .back()
                                        .getAsString()
                                        .c_str());
                this->print_and_log(
                    "[DEBUG POWER_EVENTS] event_code: %u\n",
                    static_cast<unsigned>(
                        this->power_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log("[DEBUG POWER_EVENTS] last_download_time: %s\n",
                                    this->DB_parameter.last_download_time.c_str());
                this->print_and_log("[DEBUG POWER_EVENTS] gateway_id: %s\n",
                                    this->DB_parameter.gateway_id.c_str());
                this->print_and_log("[DEBUG POWER_EVENTS] request_id: %zu\n",
                                    this->DB_parameter.req_id);
                this->print_and_log("[DEBUG POWER_EVENTS] push_alaram: %d\n",
                                    this->DB_parameter.push_alaram);
                this->print_and_log("[DEBUG POWER_EVENTS] error_code: %d\n", err_code);
                this->print_and_log("[DEBUG POWER_EVENTS] tamper_type_index: %u\n",
                                    tamper_type_index);

                snprintf(
                    query_buf, sizeof(query_buf),
                    "INSERT INTO power_failure_tamper_data("
                    "meter_mac_address,meter_serial_number,date_time_of_event,event_"
                    "code,"
                    "last_download_time,gateway_id,request_id,push_alaram,error_code,"
                    "tamper_type_index) "
                    "VALUES('%s','%s','%s',%u,'%s','%s',%zu,%d,%d,%u)",

                    this->DB_parameter.meter_mac_address.c_str(),
                    this->DB_parameter.meter_serial_no.c_str(),
                    this->power_event.data[EVENT_DATA_INDEX_RTC]
                        .back()
                        .getAsString()
                        .c_str(),
                    static_cast<unsigned>(
                        this->power_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)),

                    this->DB_parameter.last_download_time.c_str(),
                    this->DB_parameter.gateway_id.c_str(), this->DB_parameter.req_id,
                    this->DB_parameter.push_alaram, err_code, tamper_type_index);
                break;
            }
            case DATA_TYPE_TRANSACTIONAL_EVENTS:
            {
                this->validate_transaction_event_for_db();
                tamper_type_index = 4;
                this->print_and_log("Transactional Event Profile\n");

                // Debug prints for TRANSACTIONAL_EVENTS
                this->print_and_log(
                    "[DEBUG TRANSACTIONAL_EVENTS] meter_mac_address: %s\n",
                    this->DB_parameter.meter_mac_address.c_str());
                this->print_and_log(
                    "[DEBUG TRANSACTIONAL_EVENTS] meter_serial_number: %s\n",
                    this->DB_parameter.meter_serial_no.c_str());
                this->print_and_log(
                    "[DEBUG TRANSACTIONAL_EVENTS] date_time_of_event: %s\n",
                    this->transaction_event.data[EVENT_DATA_INDEX_RTC]
                        .back()
                        .getAsString()
                        .c_str());
                this->print_and_log(
                    "[DEBUG TRANSACTIONAL_EVENTS] event_code: %u\n",
                    static_cast<unsigned>(
                        this->transaction_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log(
                    "[DEBUG TRANSACTIONAL_EVENTS] last_download_time: %s\n",
                    this->DB_parameter.last_download_time.c_str());
                this->print_and_log("[DEBUG TRANSACTIONAL_EVENTS] gateway_id: %s\n",
                                    this->DB_parameter.gateway_id.c_str());
                this->print_and_log("[DEBUG TRANSACTIONAL_EVENTS] request_id: %zu\n",
                                    this->DB_parameter.req_id);
                this->print_and_log("[DEBUG TRANSACTIONAL_EVENTS] push_alaram: %d\n",
                                    this->DB_parameter.push_alaram);
                this->print_and_log("[DEBUG TRANSACTIONAL_EVENTS] error_code: %d\n",
                                    err_code);
                this->print_and_log(
                    "[DEBUG TRANSACTIONAL_EVENTS] tamper_type_index: %u\n",
                    tamper_type_index);

                snprintf(
                    query_buf, sizeof(query_buf),
                    "INSERT INTO transaction_tamper_data("
                    "meter_mac_address,meter_serial_number,date_time_of_event,event_"
                    "code,"
                    "last_download_time,gateway_id,request_id,push_alaram,error_code,"
                    "tamper_type_index) "
                    "VALUES('%s','%s','%s',%u,'%s','%s',%zu,%d,%d,%u)",

                    this->DB_parameter.meter_mac_address.c_str(),
                    this->DB_parameter.meter_serial_no.c_str(),
                    this->transaction_event.data[EVENT_DATA_INDEX_RTC]
                        .back()
                        .getAsString()
                        .c_str(),
                    static_cast<unsigned>(
                        this->transaction_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)),

                    this->DB_parameter.last_download_time.c_str(),
                    this->DB_parameter.gateway_id.c_str(), this->DB_parameter.req_id,
                    this->DB_parameter.push_alaram, err_code, tamper_type_index);

                break;
            }
            case DATA_TYPE_OTHER_EVENTS:
            {
                this->validate_other_event_for_db();
                tamper_type_index = 5;
                this->print_and_log("Other Event Profile\n");

                // Debug prints for OTHER_EVENTS
                this->print_and_log("[DEBUG OTHER_EVENTS] meter_mac_address: %s\n",
                                    this->DB_parameter.meter_mac_address.c_str());
                this->print_and_log("[DEBUG OTHER_EVENTS] meter_serial_number: %s\n",
                                    this->DB_parameter.meter_serial_no.c_str());
                this->print_and_log("[DEBUG OTHER_EVENTS] date_time_of_event: %s\n",
                                    this->other_event.data[EVENT_DATA_INDEX_RTC]
                                        .back()
                                        .getAsString()
                                        .c_str());
                this->print_and_log(
                    "[DEBUG OTHER_EVENTS] event_code: %u\n",
                    static_cast<unsigned>(
                        this->other_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log(
                    "[DEBUG OTHER_EVENTS] current: %.2f\n",
                    this->other_event.data[EVENT_DATA_INDEX_CURRENT].back().getAsFloat(
                        0.01f));
                this->print_and_log(
                    "[DEBUG OTHER_EVENTS] voltage: %.2f\n",
                    this->other_event.data[EVENT_DATA_INDEX_VOLTAGE].back().getAsFloat(
                        0.01f));
                this->print_and_log(
                    "[DEBUG OTHER_EVENTS] power_factor: %.2f\n",
                    this->other_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR]
                        .back()
                        .getAsFloat(0.001f));
                this->print_and_log(
                    "[DEBUG OTHER_EVENTS] cumulative_kwh: %.2f\n",
                    this->other_event
                        .data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH]
                        .back()
                        .getAsFloat(0.001f));
                this->print_and_log(
                    "[DEBUG OTHER_EVENTS] cumulative_tamper_count: %u\n",
                    static_cast<unsigned>(
                        this->other_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log("[DEBUG OTHER_EVENTS] last_download_time: %s\n",
                                    this->DB_parameter.last_download_time.c_str());
                this->print_and_log("[DEBUG OTHER_EVENTS] request_id: %zu\n",
                                    this->DB_parameter.req_id);
                this->print_and_log("[DEBUG OTHER_EVENTS] push_alaram: %d\n",
                                    this->DB_parameter.push_alaram);
                this->print_and_log("[DEBUG OTHER_EVENTS] error_code: %d\n", err_code);
                this->print_and_log("[DEBUG OTHER_EVENTS] tamper_type_index: %u\n",
                                    tamper_type_index);
                this->print_and_log("[DEBUG OTHER_EVENTS] gateway_id: %s\n",
                                    this->gateway_id);

                snprintf(
                    query_buf, sizeof(query_buf),
                    "INSERT INTO other_utility_based_tamper_data("
                    "meter_mac_address,meter_serial_number,date_time_of_event,event_"
                    "code,"
                    "current,"
                    "voltage,power_factor,cumulative_kwh,cumulative_tamper_count,"
                    "last_download_time,request_id,push_alaram,error_code,tamper_type_"
                    "index,gateway_id) "
                    "VALUES('%s','%s','%s',%u,%.2f,%.2f,%.2f,%.2f,%u,'%s',%zu,%d,%d,%"
                    "u,'%s')",

                    this->DB_parameter.meter_mac_address.c_str(),
                    this->DB_parameter.meter_serial_no.c_str(),
                    this->other_event.data[EVENT_DATA_INDEX_RTC]
                        .back()
                        .getAsString()
                        .c_str(),
                    static_cast<unsigned>(
                        this->other_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)),

                    this->other_event.data[EVENT_DATA_INDEX_CURRENT].back().getAsFloat(
                        0.01f),
                    this->other_event.data[EVENT_DATA_INDEX_VOLTAGE].back().getAsFloat(
                        0.01f),
                    this->other_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR]
                        .back()
                        .getAsFloat(0.001f),
                    this->other_event
                        .data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH]
                        .back()
                        .getAsFloat(0.001f),
                    static_cast<unsigned>(
                        this->other_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT]
                            .back()
                            .getAsFloat(1.0)),

                    this->DB_parameter.last_download_time.c_str(),
                    this->DB_parameter.req_id, this->DB_parameter.push_alaram, err_code,
                    tamper_type_index, this->gateway_id);
                break;
            }
            case DATA_TYPE_NON_ROLL_OVER_EVENTS:
            {
                this->validate_non_rollover_event_for_db();
                tamper_type_index = 6;
                this->print_and_log("Non-Roll-Over Event Profile\n");

                // Debug prints for NON_ROLL_OVER_EVENTS
                this->print_and_log(
                    "[DEBUG NON_ROLL_OVER_EVENTS] meter_mac_address: %s\n",
                    this->DB_parameter.meter_mac_address.c_str());
                this->print_and_log(
                    "[DEBUG NON_ROLL_OVER_EVENTS] meter_serial_number: %s\n",
                    this->DB_parameter.meter_serial_no.c_str());
                this->print_and_log(
                    "[DEBUG NON_ROLL_OVER_EVENTS] date_time_of_event: %s\n",
                    this->non_roll_over_event.data[EVENT_DATA_INDEX_RTC]
                        .back()
                        .getAsString()
                        .c_str());
                this->print_and_log(
                    "[DEBUG NON_ROLL_OVER_EVENTS] event_code: %u\n",
                    static_cast<unsigned>(
                        this->non_roll_over_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log(
                    "[DEBUG NON_ROLL_OVER_EVENTS] last_download_time: %s\n",
                    this->DB_parameter.last_download_time.c_str());
                this->print_and_log("[DEBUG NON_ROLL_OVER_EVENTS] gateway_id: %s\n",
                                    this->DB_parameter.gateway_id.c_str());
                this->print_and_log("[DEBUG NON_ROLL_OVER_EVENTS] request_id: %zu\n",
                                    this->DB_parameter.req_id);
                this->print_and_log("[DEBUG NON_ROLL_OVER_EVENTS] push_alaram: %d\n",
                                    this->DB_parameter.push_alaram);
                this->print_and_log("[DEBUG NON_ROLL_OVER_EVENTS] error_code: %d\n",
                                    err_code);
                this->print_and_log(
                    "[DEBUG NON_ROLL_OVER_EVENTS] tamper_type_index: %u\n",
                    tamper_type_index);

                snprintf(
                    query_buf, sizeof(query_buf),
                    "INSERT INTO non_roll_over_tamper_data("
                    "meter_mac_address,meter_serial_number,date_time_of_event,event_"
                    "code,"
                    "last_download_time,gateway_id,request_id,push_alaram,error_code,"
                    "tamper_type_index) "
                    "VALUES('%s','%s','%s',%u,'%s','%s',%zu,%d,%d,%u)",

                    this->DB_parameter.meter_mac_address.c_str(),
                    this->DB_parameter.meter_serial_no.c_str(),
                    this->non_roll_over_event.data[EVENT_DATA_INDEX_RTC]
                        .back()
                        .getAsString()
                        .c_str(),
                    static_cast<unsigned>(
                        this->non_roll_over_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)),

                    this->DB_parameter.last_download_time.c_str(),
                    this->DB_parameter.gateway_id.c_str(), this->DB_parameter.req_id,
                    this->DB_parameter.push_alaram, err_code, tamper_type_index);
                break;
            }
            case DATA_TYPE_CONTROL_EVENTS:
            {
                this->validate_control_event_for_db();
                tamper_type_index = 7;
                this->print_and_log("Control Event Profile\n");

                // Debug prints for CONTROL_EVENTS
                this->print_and_log("[DEBUG CONTROL_EVENTS] meter_mac_address: %s\n",
                                    this->DB_parameter.meter_mac_address.c_str());
                this->print_and_log("[DEBUG CONTROL_EVENTS] meter_serial_number: %s\n",
                                    this->DB_parameter.meter_serial_no.c_str());
                this->print_and_log("[DEBUG CONTROL_EVENTS] date_time_of_event: %s\n",
                                    this->control_event.data[EVENT_DATA_INDEX_RTC]
                                        .back()
                                        .getAsString()
                                        .c_str());
                this->print_and_log(
                    "[DEBUG CONTROL_EVENTS] event_code: %u\n",
                    static_cast<unsigned>(
                        this->control_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)));
                this->print_and_log("[DEBUG CONTROL_EVENTS] last_download_time: %s\n",
                                    this->DB_parameter.last_download_time.c_str());
                this->print_and_log("[DEBUG CONTROL_EVENTS] gateway_id: %s\n",
                                    this->DB_parameter.gateway_id.c_str());
                this->print_and_log("[DEBUG CONTROL_EVENTS] request_id: %zu\n",
                                    this->DB_parameter.req_id);
                this->print_and_log("[DEBUG CONTROL_EVENTS] push_alaram: %d\n",
                                    this->DB_parameter.push_alaram);
                this->print_and_log("[DEBUG CONTROL_EVENTS] error_code: %d\n",
                                    err_code);
                this->print_and_log("[DEBUG CONTROL_EVENTS] tamper_type_index: %u\n",
                                    tamper_type_index);
                snprintf(
                    query_buf, sizeof(query_buf),
                    "INSERT INTO control_events_tamper_data("
                    "meter_mac_address,meter_serial_number,date_time_of_event,event_"
                    "code,"
                    "last_download_time,gateway_id,request_id,push_alaram,error_code,"
                    "tamper_type_index) "
                    "VALUES('%s','%s','%s',%u,'%s','%s',%zu,%d,%d,%u)",

                    this->DB_parameter.meter_mac_address.c_str(),
                    this->DB_parameter.meter_serial_no.c_str(),
                    this->control_event.data[EVENT_DATA_INDEX_RTC]
                        .back()
                        .getAsString()
                        .c_str(),
                    static_cast<unsigned>(
                        this->control_event.data[EVENT_DATA_INDEX_EVENT_CODE]
                            .back()
                            .getAsFloat(1.0)),

                    this->DB_parameter.last_download_time.c_str(),
                    this->DB_parameter.gateway_id.c_str(), this->DB_parameter.req_id,
                    this->DB_parameter.push_alaram, err_code, tamper_type_index);

                break;
            }
            default:
                this->print_and_log("DEFAULT\n");
            }

            int db_result = execute_query(query_buf); // 0=SUCCESS, non-zero=FAILURE

            if (db_result == 0)
            { // ✅ SUCCESS
                this->print_and_log("[DB] 🗄️ INSERT ✅ | Type=%u | ReqID=%zu\n",
                                    this->tamper_download_type,
                                    this->DB_parameter.req_id);
            }
            else
            { // ✅ FAILURE
                this->print_and_log("[DB] 🗄️ INSERT ❌ | Type=%u \n",
                                    this->tamper_download_type);
            }
            clear_profile_for_type(this->tamper_download_type);
        }
    }

    if (event_type == EVENT_ALL)
    {
        // DON'T advance offset here - let log_dlms_data_type handle it
        this->index_count = 0;
        this->print_and_log("=== END EVENT INDEXES SUMMARY ===\n");
    }
}
void Client::parse_all_tamper_metadata(const uint8_t *data, size_t length)
{
    this->print_and_log("%s start length=%zu\n",
                        __FUNCTION__, length);

    // ── Minimum length guard ──────────────────────────────────────
    // Need at least 9 (header) + 16 (one record) = 25 bytes
    if (!data || length < 25)
    {
        this->print_and_log("%s: payload too short (%zu < 25)\n",
                            __FUNCTION__, length);
        return;
    }

    // ── Parse the single 16-byte record from offset 9 ────────────
    // Layout per record:
    // [base+0]        = event_index
    // [base+1..2]     = no_of_records   (uint16 big-endian)
    // [base+3..6]     = capture_period  (uint32 big-endian)
    // [base+7]        = sort_method
    // [base+8..11]    = current_entries (uint32 big-endian)
    // [base+12..15]   = max_records     (uint32 big-endian)

    uint8_t base = 9;                                               // single record — no loop, fixed offset
    uint8_t sub_command = ((data[6] >> 4) * 10) + (data[6] & 0x0F); // 11=voltage, 12=current, 13=power, 14=transaction, 15=other, 16=non_roll_over, 17=control    // Bounds check before accessing base+15
    // if ((size_t)(base + 16) >= length)
    // {
    //     this->print_and_log("%s: record extends beyond buffer\n",
    //                         __FUNCTION__);
    //     return;
    // }

    uint8_t event_index = data[base];
    uint16_t no_of_records = ((uint16_t)data[base + 1] << 8) | (uint16_t)data[base + 2];
    uint32_t capture_period = ((uint32_t)data[base + 3] << 24) | ((uint32_t)data[base + 4] << 16) | ((uint32_t)data[base + 5] << 8) | (uint32_t)data[base + 6];
    uint8_t sort_method = data[base + 7];
    uint32_t current_entries = ((uint32_t)data[base + 8] << 24) | ((uint32_t)data[base + 9] << 16) | ((uint32_t)data[base + 10] << 8) | (uint32_t)data[base + 11];
    uint32_t max_records = ((uint32_t)data[base + 12] << 24) | ((uint32_t)data[base + 13] << 16) | ((uint32_t)data[base + 14] << 8) | (uint32_t)data[base + 15];

    this->print_and_log("[META] sub=%d event_index=%d no_of_records=%u"
                        " period=%u current=%u max=%u\n",
                        sub_command, event_index, no_of_records,
                        capture_period, current_entries, max_records);

    // ── Store in class variable (matches existing pattern) ────────
    this->event_data.data[event_index].resize(6);
    this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_INDEX]
        .setUint8(event_index);
    this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_NO_OF_RECORDS]
        .setUint16(no_of_records);
    this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_CAPTURE_PERIOD]
        .setUint32(capture_period);
    this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_SORT_METHOD]
        .setUint8(sort_method);
    this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_CURRENT_ENTRIES]
        .setUint32(current_entries);
    this->event_data.data[event_index][EVENT_DATA_INDEX_FIELD_MAX_RECORDS]
        .setUint32(max_records);

    this->event_no_of_index[sub_command - 11] = (uint8_t)no_of_records;

    this->print_and_log("[META] index[%d]: SUBCOMMAND= %d,",
                        sub_command - 11, sub_command);

    client_get_time(this->DB_parameter.last_download_time, 2);

    // ── Map sub_command → column prefix ──────────────────────────
    // 11=voltage  12=current  13=power  14=transaction
    // 15=other    16=non_roll_over      17=control
    const char *col_prefix = nullptr;

    switch (sub_command)
    {
    case 11:
        col_prefix = "voltage";
        break;
    case 12:
        col_prefix = "current";
        break;
    case 13:
        col_prefix = "power";
        break;
    case 14:
        col_prefix = "transaction";
        break;
    case 15:
        col_prefix = "other";
        break;
    case 16:
        col_prefix = "non_roll_over";
        break;
    case 17:
        col_prefix = "control";
        break;
    default:
        this->print_and_log("[META] unknown sub_command=%d\n",
                            sub_command);
        return;
    }

    this->print_and_log("[META] mapped to prefix='%s'\n", col_prefix);

    char query_buf[MAX_QUERY_BUFFER] = {0};
    char check_buf[512] = {0};

    // ── Check if row already exists for this meter ────────────────
    snprintf(check_buf, sizeof(check_buf),
             "SELECT CASE WHEN COUNT(*) > 0 THEN 1 ELSE 0 END AS result"
             " FROM dlms_all_tamper"
             " WHERE meter_mac_address = '%s'"
             "   AND gateway_id        = '%s';",
             this->DB_parameter.meter_mac_address.c_str(),
             this->gateway_id);

    if (this->execute_query(check_buf) != 0)
    {
        this->print_and_log("[META] existence check query failed\n");
        return;
    }

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
    {
        this->print_and_log("[META] mysql_store_result failed\n");
        return;
    }

    MYSQL_ROW chk_row = mysql_fetch_row(res);
    bool row_exists = false;
    if (chk_row && chk_row[0])
        row_exists = (std::stoi(chk_row[0]) == 1);
    mysql_free_result(res);

    this->print_and_log("[META] row_exists=%s\n",
                        row_exists ? "TRUE" : "FALSE");

    if (!row_exists)
    {
        // ── INSERT: all 7 event groups = 0, only current group filled
        // Build the INSERT with all 28 event columns (7 groups × 4 cols)
        // All zero except the ones matching col_prefix

        // Helper values for the active group
        uint32_t v_nor = 0, v_per = 0, v_cur = 0, v_max = 0;
        uint32_t c_nor = 0, c_per = 0, c_cur = 0, c_max = 0;
        uint32_t p_nor = 0, p_per = 0, p_cur = 0, p_max = 0;
        uint32_t t_nor = 0, t_per = 0, t_cur = 0, t_max = 0;
        uint32_t o_nor = 0, o_per = 0, o_cur = 0, o_max = 0;
        uint32_t nr_nor = 0, nr_per = 0, nr_cur = 0, nr_max = 0;
        uint32_t ct_nor = 0, ct_per = 0, ct_cur = 0, ct_max = 0;

        // Assign received values to the correct group
        switch (sub_command)
        {
        case 11:
            v_nor = no_of_records;
            v_per = capture_period;
            v_cur = current_entries;
            v_max = max_records;
            break;
        case 12:
            c_nor = no_of_records;
            c_per = capture_period;
            c_cur = current_entries;
            c_max = max_records;
            break;
        case 13:
            p_nor = no_of_records;
            p_per = capture_period;
            p_cur = current_entries;
            p_max = max_records;
            break;
        case 14:
            t_nor = no_of_records;
            t_per = capture_period;
            t_cur = current_entries;
            t_max = max_records;
            break;
        case 15:
            o_nor = no_of_records;
            o_per = capture_period;
            o_cur = current_entries;
            o_max = max_records;
            break;
        case 16:
            nr_nor = no_of_records;
            nr_per = capture_period;
            nr_cur = current_entries;
            nr_max = max_records;
            break;
        case 17:
            ct_nor = no_of_records;
            ct_per = capture_period;
            ct_cur = current_entries;
            ct_max = max_records;
            break;
        }

        snprintf(query_buf, sizeof(query_buf),
                 "INSERT INTO dlms_all_tamper ("
                 "gateway_id, meter_mac_address, meter_serial_number,"
                 "voltage_no_of_records,     voltage_period,"
                 "voltage_current_record,    voltage_max_records,"
                 "current_no_of_records,     current_period,"
                 "current_current_record,    current_max_records,"
                 "power_no_of_records,       power_period,"
                 "power_current_record,      power_max_records,"
                 "transaction_no_of_records, transaction_period,"
                 "transaction_current_record,transaction_max_records,"
                 "other_no_of_records,       other_period,"
                 "other_current_record,      other_max_records,"
                 "non_roll_over_no_of_records, non_roll_over_period,"
                 "non_roll_over_current_record,non_roll_over_max_records,"
                 "control_no_of_records,     control_period,"
                 "control_current_record,    control_max_records,"
                 "error_code, request_id, last_download_time"
                 ") VALUES ("
                 "'%s','%s','%s',"
                 "%u,%u,%u,%u," /* voltage   */
                 "%u,%u,%u,%u," /* current   */
                 "%u,%u,%u,%u," /* power     */
                 "%u,%u,%u,%u," /* transaction */
                 "%u,%u,%u,%u," /* other     */
                 "%u,%u,%u,%u," /* non_roll_over */
                 "%u,%u,%u,%u," /* control   */
                 "'0','%zu','%s'"
                 ");",
                 this->gateway_id,
                 this->DB_parameter.meter_mac_address.c_str(),
                 this->DB_parameter.meter_serial_no.c_str(),
                 v_nor, v_per, v_cur, v_max,
                 c_nor, c_per, c_cur, c_max,
                 p_nor, p_per, p_cur, p_max,
                 t_nor, t_per, t_cur, t_max,
                 o_nor, o_per, o_cur, o_max,
                 nr_nor, nr_per, nr_cur, nr_max,
                 ct_nor, ct_per, ct_cur, ct_max,
                 this->DB_parameter.req_id,
                 this->DB_parameter.last_download_time.c_str());

        if (this->execute_query(query_buf) == 0)
        {
            this->print_and_log("[META] ✅ INSERT OK sub=%d prefix=%s"
                                " no_of=%u period=%u cur=%u max=%u\n",
                                sub_command, col_prefix,
                                no_of_records, capture_period,
                                current_entries, max_records);
        }
        else
        {
            this->print_and_log("[META] ❌ INSERT FAILED sub=%d\n",
                                sub_command);
        }
    }
    else
    {
        // ── UPDATE: only the 4 columns for this sub_command ───────
        // col_prefix is e.g. "voltage" → updates:
        //   voltage_no_of_records, voltage_period,
        //   voltage_current_record, voltage_max_records

        snprintf(query_buf, sizeof(query_buf),
                 "UPDATE dlms_all_tamper"
                 " SET %s_no_of_records = %u,"
                 " %s_period = %u,"
                 " %s_current_record = %u,"
                 " %s_max_records = %u,"
                 " last_download_time = '%s',"
                 " request_id = '%zu'"
                 " WHERE meter_mac_address = '%s'"
                 " AND gateway_id = '%s';",
                 col_prefix, no_of_records,
                 col_prefix, capture_period,
                 col_prefix, current_entries,
                 col_prefix,
                 max_records,
                 this->DB_parameter.last_download_time.c_str(),
                 this->DB_parameter.req_id,
                 this->DB_parameter.meter_mac_address.c_str(),
                 this->gateway_id);

        if (this->execute_query(query_buf) == 0)
        {
            this->print_and_log("[META] ✅ UPDATE OK sub=%d prefix=%s"
                                " no_of=%u period=%u cur=%u max=%u\n",
                                sub_command, col_prefix,
                                no_of_records, capture_period,
                                current_entries, max_records);
        }
        else
        {
            this->print_and_log("[META] ❌ UPDATE FAILED sub=%d"
                                " prefix=%s\n",
                                sub_command, col_prefix);
        }
    }
}

// Helper function to format 4-byte timestamp
std::string Client::format_timestamp(uint32_t hex_timestamp)
{
    // this->print_and_log("[DEBUG] Raw hex timestamp = 0x%08X (%u)\n",
    // hex_timestamp, hex_timestamp);

    time_t unix_time = static_cast<time_t>(hex_timestamp);

    std::tm *timeinfo = std::localtime(&unix_time);
    if (!timeinfo)
    {
        this->print_and_log(
            "[ERROR] std::localtime() failed - invalid timestamp\n");
        return "1970-01-01 00:00:00"; // Fallback
    }

    char buffer[32];
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", timeinfo) ==
        0)
    {
        this->print_and_log("[ERROR] strftime() failed\n");
        return "Format failed";
    }

    std::string result(buffer);
    // this->print_and_log("[SUCCESS] Formatted = %s\n", result.c_str());
    return result;
}

int Client::handle_single_obis_read(const OtaCmdResponse *response,
                                    uint16_t dlms_len)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    uint8_t command = response->data[5]; // 00=READ, 01=WRITE
    uint8_t sub_command =
        response->data[6]; // OBIS type: 0x02=RTC, 0x01=Period, etc.

    singleObisData.command.push_back(command);
    singleObisData.sub_command.push_back(sub_command);
    // Fixed: Correct command validation (was using wrong operator)
    if (command != 0x00 && command != 0x01)
    {
        this->print_and_log("Expected READ(0x00) or WRITE(0x01), got 0x%02X\n",
                            command);
        return INVALID_RESPONSE;
    }
    if (command == 0x00)
        this->DB_parameter.command = 0;
    else
        this->DB_parameter.command = 1;

    uint8_t offset = 8; // offset pointing to no.of records position index

    this->print_and_log("[SUB_COMMAND] = 0x%0X\n", sub_command);
    // **SWITCH ON SUB_COMMAND** (OBIS object identifier)
    switch (sub_command)
    {
    case SINGLE_OBIS_RTC: // RTC Read/Write (0.0.1.0.0.255)
    {
        uint8_t status = response->data[offset + 2];
        uint8_t data_type = response->data[offset + 3];

        if (command == 0x00)
        {
            if (data_type == 0x19 && status == 0x00)
            {
                uint32_t timestamp = (response->data[offset + 4] << 24) |
                                     (response->data[offset + 5] << 16) |
                                     (response->data[offset + 6] << 8) |
                                     response->data[offset + 7];
                timestamp += 0x386CF628;
                this->singleObisData.rtc_timestamp.push_back(timestamp);
                this->singleObisData.rtc_formatted = format_timestamp(timestamp);

                this->print_and_log("[RTC READ] = %s \n",
                                    this->singleObisData.rtc_formatted.c_str());
            }
            else
            {
                this->print_and_log(
                    "Invalid Structure [DATA_TYPE] = 0x%02X, [STATUS] = 0x%02X\n",
                    data_type, status);
                return INVALID_RESPONSE;
            }
        }
        else
        {
            if (response->data[7] == 0x00)
            {
                this->pp_write_payload_tail += 0x386CF628;
                this->singleObisData.rtc_timestamp.push_back(
                    this->pp_write_payload_tail);
                this->singleObisData.rtc_formatted =
                    format_timestamp(this->pp_write_payload_tail);
                this->print_and_log("[RTC WRITE] = %s \n",
                                    this->singleObisData.rtc_formatted.c_str());
                this->print_and_log("[RTC WRITE] = SUCCESS\n");
            }
            else
            {
                this->print_and_log("RTC WRITE FAILED [STATUS] = 0x%02X\n",
                                    response->data[7]);
                return INVALID_RESPONSE;
            }
        }
        break;
    }

    case SINGLE_OBIS_INTEGRATION_OR_CAPTURE_PERIOD: // Integration/Profile Capture
                                                    // Period (1.0.0.8.0/4.255)
    {
        uint8_t status = response->data[offset + 2];
        uint8_t data_type = response->data[offset + 3];
        uint16_t period_seconds;

        if (command == 0x00)
        {
            if (data_type == 0x06 && status == 0x00)
            {
                // Little-endian uint32_t
                period_seconds =
                    (response->data[offset + 6] << 8) | response->data[offset + 7];

                this->singleObisData.period_seconds.push_back(period_seconds);
                this->print_and_log("[PERIOD READ] = %u seconds \n",
                                    singleObisData.period_seconds.back());
                this->print_and_log("[BYTES 1] = 0x%02X ,[BYTES 2] = 0x%02X \n",
                                    response->data[offset + 7],
                                    response->data[offset + 6]);
            }
            else
            {
                this->print_and_log(
                    "Invalid Structure [DATA_TYPE] = 0x%02X,[STATUS] = 0x%02X\n",
                    data_type, status);
                return INVALID_RESPONSE;
            }
        }
        else
        {
            if (response->data[7] == 0x00)
            {
                period_seconds = static_cast<uint16_t>(pp_write_payload_tail & 0xFFFF);
                this->singleObisData.period_seconds.push_back(period_seconds);
                this->print_and_log("[PERIOD WRITE] = %u seconds \n",
                                    singleObisData.period_seconds.back());
                this->print_and_log("[PERIOD WRITE] = SUCCESS\n");
            }
            else
            {
                this->print_and_log("Period WRITE FAILED [STATUS] = 0x%02X\n",
                                    response->data[7]);
                return INVALID_RESPONSE;
            }
        }
        break;
    }

    case SINGLE_OBIS_LOAD_LIMIT: // Load Limit (0.0.17.0.0.255)
    {
        uint8_t data_index = response->data[offset + 1];
        uint16_t load_limit;
        if (command == 0x00)
        {
            if (data_index == 0x04)
            {
                load_limit =
                    (response->data[offset + 6] << 8) | response->data[offset + 7];
                singleObisData.load_limit.push_back(load_limit);
                this->print_and_log("[LOAD LIMIT READ] = 0x%02X\n",
                                    singleObisData.load_limit.back());
            }
            else
            {
                this->print_and_log("Invalid Structure [DATA_INDEX] = 0x%02X\n",
                                    data_index);
                return INVALID_RESPONSE;
            }
        }
        else
        {
            if (response->data[7] == 0x00)
            {
                load_limit = static_cast<uint16_t>(pp_write_payload_tail & 0xFFFF);
                singleObisData.load_limit.push_back(load_limit);
                this->print_and_log("[LOAD LIMIT WRITE] = 0x%02X\n",
                                    singleObisData.load_limit.back());
                this->print_and_log("[LOAD LIMIT WRITE] = SUCCESS\n");
            }
            else
            {
                this->print_and_log("Load Limit WRITE FAILED [STATUS] = 0x%02X\n",
                                    response->data[7]);
                return INVALID_RESPONSE;
            }
        }
        break;
    }

    case SINGLE_OBIS_LOAD_STATUS: // Load Disconnect/Reconnect Status
                                  // (0.0.96.3.10.255)(PING METER)
    {
        if (command == 0x01)
        {
            singleObisData.load_status.push_back(response->data[7]);
            this->print_and_log("[LOAD STATUS WRITE] = 0x%02X\n",
                                singleObisData.load_status.back());
        }
        else
        {
            uint8_t status = response->data[11];
            singleObisData.load_status.push_back(status);
            singleObisData.load_status_str =
                (status == 1) ? "CONNECTED" : "DISCONNECTED";
            this->print_and_log("[LOAD STATUS READ] = %s (0x%02X)\n",
                                singleObisData.load_status_str.c_str(), status);
        }
        break;
    }

    case SINGLE_OBIS_ACTION_SCHEDULE: // Single Action Scheduler (0.0.15.0.0.255)
    {
        uint8_t status = response->data[offset + 2];
        uint8_t data_type = response->data[offset + 3];
        uint8_t no_of_elements = response->data[offset + 4];

        if (command == 0x00)
        {
            if (data_type == 0x01 && no_of_elements == 0x01 && status == 0x00)
            {
                uint8_t elem_data_type = response->data[offset + 5];

                if (elem_data_type == 0x1B)
                {
                    uint32_t scheduler_time = (response->data[offset + 6] << 24) |
                                              (response->data[offset + 7] << 16) |
                                              (response->data[offset + 8] << 8) |
                                              response->data[offset + 9];

                    singleObisData.scheduler_timestamp.push_back(scheduler_time);
                    singleObisData.scheduler_formatted = format_timestamp(scheduler_time);
                    this->print_and_log("[ACTION SCHEDULER READ] = %s \n",
                                        singleObisData.scheduler_formatted.c_str());
                }
            }
            else
            {
                this->print_and_log("Invalid Structure [DATA_TYPE] = 0x%02X\n",
                                    data_type);
                return INVALID_RESPONSE;
            }
        }
        else
        {
            if (response->data[7] == 0x00)
            {
                this->pp_write_payload_tail += 0x386CF628;
                singleObisData.scheduler_timestamp.push_back(
                    this->pp_write_payload_tail);
                singleObisData.scheduler_formatted =
                    format_timestamp(this->pp_write_payload_tail);
                this->print_and_log("[ACTION SCHEDULER WRITE] = %s \n",
                                    singleObisData.scheduler_formatted.c_str());
                this->print_and_log("[ACTION SCHEDULER] = SUCCESS\n");
            }
            else
            {
                this->print_and_log("ACTION SCHEDULER WRITE FAILED [STATUS] = 0x%0X\n",
                                    response->data[7]);
                return INVALID_RESPONSE;
            }
        }
        break;
    }

    default:
        this->print_and_log("Unknown SUB COMMAND 0x%02X (CMD=0x%02X)\n",
                            sub_command, command);
        this->print_data_in_hex(const_cast<uint8_t *>(response->data), dlms_len);
        return INVALID_RESPONSE;
    }

    return SUCCESS;
}

// Helper functions (add these to Client class)
uint32_t Client::extract_u32(const OtaCmdResponse *response, uint8_t offset,
                             uint8_t data_off)
{
    return (static_cast<uint32_t>(response->data[offset + data_off]) << 24) |
           (static_cast<uint32_t>(response->data[offset + data_off + 1]) << 16) |
           (static_cast<uint32_t>(response->data[offset + data_off + 2]) << 8) |
           static_cast<uint32_t>(response->data[offset + data_off + 3]);
}

uint16_t Client::extract_u16(const OtaCmdResponse *response, uint8_t offset,
                             uint8_t data_off)
{
    return (static_cast<uint16_t>(response->data[offset + data_off]) << 8) |
           static_cast<uint16_t>(response->data[offset + data_off + 1]);
}

/**
 * Parse DLMS DateTime (12-byte Octet String) → "YYYY-MM-DD HH:MM" format
 * Input: 0C 07 D0 01 01 FF 00 00 FF FF 01 4A 00 → "2027-01-01 00:00"
 */
std::string Client::parse_dlms_datetime(const uint8_t *data)
{
    // Debug: print 12 bytes we are about to parse
    char dbg[64] = {0};
    snprintf(dbg, sizeof(dbg),
             "DATE TIME RAW: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X "
             "%02X %02X",
             data[0], data[1], data[2], data[3], data[4], data[5], data[6],
             data[7], data[8], data[9], data[10], data[11]);
    this->print_and_log("%s\n", dbg);
    // DLMS DateTime: year(2, big-endian), month, day, dow, hour, min, sec, hsec,
    // dev(2), status
    uint16_t year = (static_cast<uint16_t>(data[0]) << 8) | data[1]; // big-endian
    uint8_t month = data[2];
    uint8_t day = data[3];
    // data[4] = day of week (ignored here)
    uint8_t hour = data[5];
    uint8_t min = data[6];
    // data[7] = seconds, data[8] = hundredatahs (ignored or use if you want)

    // Handle unspecified values (0xFF -> defaults)
    if (year == 0xFFFF || year == 0)
        year = 2000;
    if (month == 0xFF || month == 0)
        month = 1;
    if (day == 0xFF || day == 0)
        day = 1;
    if (hour == 0xFF)
        hour = 0;
    if (min == 0xFF)
        min = 0;

    char buf[32];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u",
             static_cast<unsigned>(year), static_cast<unsigned>(month),
             static_cast<unsigned>(day), static_cast<unsigned>(hour),
             static_cast<unsigned>(min));

    return std::string(buf);
}

bool Client::update_odm_db(uint8_t download_data_type)
{
    char query_buf[MAX_QUERY_BUFFER] = {0};
    // uint8_t err_code = 1;
    //  uint8_t tamper_type_index;

    load_scaler_details_from_db(this->DB_parameter.meter_serial_no,
                                this->gateway_id, this);
    switch (download_data_type)
    {
    case DATA_TYPE_NP:
    {
        return process_NP_case();
    }
    case DATA_TYPE_IP:
    {
        return process_IP_case();
    }
    case DATA_TYPE_BHP:
    {
        return process_BHP_case(download_data_type);
    }
    case DATA_TYPE_DLP:
    {
        return process_DLP_case(download_data_type);
    }
    case DATA_TYPE_BLP:
    {
        return process_BLP_case(download_data_type);
    }
    case DATA_TYPE_ALL_EVENTS:
    {
        return process_AllEvents_case(download_data_type);
    }

    case DATA_TYPE_PING_NODE:
    {
        this->print_and_log("Ping Node\n");
        Update_Insert_Ping_request(download_data_type,
                                   SUCCESS_STATUS); // Insert new record
        return true;
    }
    case DATA_TYPE_PING_METER:
        this->print_and_log("Ping Meter\n");
        Update_Insert_Ping_request(download_data_type,
                                   SUCCESS_STATUS); // Insert new record
        return true;

        // **COMMANDS 15-25** - programmable_parameter_data table (COMPLETE)
    case DATA_TYPE_RTC_READ:
    case DATA_TYPE_RTC_WRITE: // RTC Read/Write

        this->print_and_log("%s\n", (download_data_type == DATA_TYPE_RTC_READ)
                                        ? "RTC Read Success"
                                        : "RTC Write Success");
        this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                                   SUCCESS_STATUS, 1);

        // Debug prints for RTC_READ/WRITE
        this->print_and_log("[DEBUG RTC] request_id: %zu\n",
                            this->DB_parameter.req_id);
        this->print_and_log("[DEBUG RTC] gateway_id: %s\n",
                            this->DB_parameter.gateway_id.c_str());
        this->print_and_log("[DEBUG RTC] meter_mac_address: %s\n",
                            this->DB_parameter.meter_mac_address.c_str());
        this->print_and_log("[DEBUG RTC] meter_serial_number: %s\n",
                            this->DB_parameter.meter_serial_no.c_str());
        this->print_and_log("[DEBUG RTC] is_read_or_write: %u\n",
                            this->DB_parameter.command);
        this->print_and_log("[DEBUG RTC] status: %d\n", this->DB_parameter.status);
        this->print_and_log("[DEBUG RTC] last_download_time: %s\n",
                            this->DB_parameter.last_download_time.c_str());
        this->print_and_log("[DEBUG RTC] real_time_clock: %s\n",
                            this->singleObisData.rtc_formatted.c_str());

        snprintf(
            query_buf, sizeof(query_buf),
            "INSERT INTO "
            "programmable_parameter_data(request_id,gateway_id,meter_mac_address,"
            "meter_serial_number,is_read_or_write,status,last_download_time,real_"
            "time_clock) VALUES(%zu,'%s','%s','%s',%u,%d,'%s','%s')",
            this->DB_parameter.req_id, this->DB_parameter.gateway_id.c_str(),
            this->DB_parameter.meter_mac_address.c_str(),
            this->DB_parameter.meter_serial_no.c_str(), this->DB_parameter.command,
            this->DB_parameter.status,
            this->DB_parameter.last_download_time.c_str(),
            this->singleObisData.rtc_formatted.c_str());

        break;

    case DATA_TYPE_DEMAND_INTEGRATION_PERIOD_READ:
    case DATA_TYPE_DEMAND_INTEGRATION_PERIOD_READ_WRITE: // Demand Integration
        // Read/Writ
        this->print_and_log(
            "%s\n", (download_data_type == DATA_TYPE_DEMAND_INTEGRATION_PERIOD_READ)
                        ? "Demand Integration Read"
                        : "Demand Integration Write");
        this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                                   SUCCESS_STATUS, 1);

        // Debug prints for DEMAND_INTEGRATION_PERIOD
        this->print_and_log("[DEBUG DEMAND_INTEGRATION] request_id: %zu\n",
                            this->DB_parameter.req_id);
        this->print_and_log("[DEBUG DEMAND_INTEGRATION] gateway_id: %s\n",
                            this->DB_parameter.gateway_id.c_str());
        this->print_and_log("[DEBUG DEMAND_INTEGRATION] meter_mac_address: %s\n",
                            this->DB_parameter.meter_mac_address.c_str());
        this->print_and_log("[DEBUG DEMAND_INTEGRATION] meter_serial_number: %s\n",
                            this->DB_parameter.meter_serial_no.c_str());
        this->print_and_log("[DEBUG DEMAND_INTEGRATION] is_read_or_write: %u\n",
                            this->DB_parameter.command);
        this->print_and_log("[DEBUG DEMAND_INTEGRATION] status: %d\n",
                            this->DB_parameter.status);
        this->print_and_log("[DEBUG DEMAND_INTEGRATION] last_download_time: %s\n",
                            this->DB_parameter.last_download_time.c_str());
        this->print_and_log(
            "[DEBUG DEMAND_INTEGRATION] period_seconds: %s\n",
            this->singleObisData.period_seconds.empty() ? "EMPTY" : "AVAILABLE");
        if (!this->singleObisData.period_seconds.empty())
        {
            this->print_and_log(
                "[DEBUG DEMAND_INTEGRATION] period_seconds.back(): %u\n",
                this->singleObisData.period_seconds.back());
        }

        if (!this->singleObisData.period_seconds.empty())
        {
            snprintf(
                query_buf, sizeof(query_buf),
                "INSERT INTO "
                "programmable_parameter_data(request_id,gateway_id,meter_mac_address,"
                "meter_serial_number,is_read_or_write,status,last_download_time,"
                "demand_intg_period) VALUES(%zu,'%s','%s','%s',%u,%d,'%s',%u)",
                this->DB_parameter.req_id, this->DB_parameter.gateway_id.c_str(),
                this->DB_parameter.meter_mac_address.c_str(),
                this->DB_parameter.meter_serial_no.c_str(),
                this->DB_parameter.command, this->DB_parameter.status,
                this->DB_parameter.last_download_time.c_str(),
                this->singleObisData.period_seconds.back());
        }
        break;

    case DATA_TYPE_CAPTURE_PERIOD_READ:
    case DATA_TYPE_CAPTURE_PERIOD_READ_WRITE: // Capture Period Read/Write
        this->print_and_log("%s\n",
                            (download_data_type == DATA_TYPE_CAPTURE_PERIOD_READ)
                                ? "Capture Period Read"
                                : "Capture Period Write");
        this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                                   SUCCESS_STATUS, 1);

        // Debug prints for CAPTURE_PERIOD
        this->print_and_log("[DEBUG CAPTURE_PERIOD] request_id: %zu\n",
                            this->DB_parameter.req_id);
        this->print_and_log("[DEBUG CAPTURE_PERIOD] gateway_id: %s\n",
                            this->DB_parameter.gateway_id.c_str());
        this->print_and_log("[DEBUG CAPTURE_PERIOD] meter_mac_address: %s\n",
                            this->DB_parameter.meter_mac_address.c_str());
        this->print_and_log("[DEBUG CAPTURE_PERIOD] meter_serial_number: %s\n",
                            this->DB_parameter.meter_serial_no.c_str());
        this->print_and_log("[DEBUG CAPTURE_PERIOD] is_read_or_write: %u\n",
                            this->DB_parameter.command);
        this->print_and_log("[DEBUG CAPTURE_PERIOD] status: %d\n",
                            this->DB_parameter.status);
        this->print_and_log("[DEBUG CAPTURE_PERIOD] last_download_time: %s\n",
                            this->DB_parameter.last_download_time.c_str());
        this->print_and_log(
            "[DEBUG CAPTURE_PERIOD] period_seconds: %s\n",
            this->singleObisData.period_seconds.empty() ? "EMPTY" : "AVAILABLE");
        if (!this->singleObisData.period_seconds.empty())
        {
            this->print_and_log("[DEBUG CAPTURE_PERIOD] period_seconds.back(): %u\n",
                                this->singleObisData.period_seconds.back());
        }

        if (!this->singleObisData.period_seconds.empty())
        {
            snprintf(
                query_buf, sizeof(query_buf),
                "INSERT INTO "
                "programmable_parameter_data(request_id,gateway_id,meter_mac_address,"
                "meter_serial_number,is_read_or_write,status,last_download_time,"
                "profile_capture_period) VALUES(%zu,'%s','%s','%s',%u,%d,'%s',%u)",
                this->DB_parameter.req_id, this->DB_parameter.gateway_id.c_str(),
                this->DB_parameter.meter_mac_address.c_str(),
                this->DB_parameter.meter_serial_no.c_str(),
                this->DB_parameter.command, this->DB_parameter.status,
                this->DB_parameter.last_download_time.c_str(),
                this->singleObisData.period_seconds.back());
        }

        break;

    case DATA_TYPE_LOAD_LIMIT_READ:
    case DATA_TYPE_LOAD_LIMIT_WRITE: // Load Limit Read/Write
        this->print_and_log("%s\n",
                            (download_data_type == DATA_TYPE_LOAD_LIMIT_READ)
                                ? "Load Limit Read"
                                : "Load Limit Write");
        this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                                   SUCCESS_STATUS, 1);

        // Debug prints for LOAD_LIMIT
        this->print_and_log("[DEBUG LOAD_LIMIT] request_id: %zu\n",
                            this->DB_parameter.req_id);
        this->print_and_log("[DEBUG LOAD_LIMIT] gateway_id: %s\n",
                            this->DB_parameter.gateway_id.c_str());
        this->print_and_log("[DEBUG LOAD_LIMIT] meter_mac_address: %s\n",
                            this->DB_parameter.meter_mac_address.c_str());
        this->print_and_log("[DEBUG LOAD_LIMIT] meter_serial_number: %s\n",
                            this->DB_parameter.meter_serial_no.c_str());
        this->print_and_log("[DEBUG LOAD_LIMIT] is_read_or_write: %u\n",
                            this->DB_parameter.command);
        this->print_and_log("[DEBUG LOAD_LIMIT] status: %d\n",
                            this->DB_parameter.status);
        this->print_and_log("[DEBUG LOAD_LIMIT] last_download_time: %s\n",
                            this->DB_parameter.last_download_time.c_str());
        this->print_and_log("[DEBUG LOAD_LIMIT] load_limit: %s\n",
                            this->singleObisData.load_limit.empty() ? "EMPTY"
                                                                    : "AVAILABLE");
        if (!this->singleObisData.load_limit.empty())
        {
            this->print_and_log("[DEBUG LOAD_LIMIT] load_limit.back(): %u\n",
                                this->singleObisData.load_limit.back());
        }

        if (!this->singleObisData.load_limit.empty())
        {
            snprintf(
                query_buf, sizeof(query_buf),
                "INSERT INTO "
                "programmable_parameter_data(request_id,gateway_id,meter_mac_address,"
                "meter_serial_number,is_read_or_write,status,last_download_time,load_"
                "limit)  VALUES(%zu,'%s','%s','%s',%u,%d,'%s',%u)",
                this->DB_parameter.req_id, this->DB_parameter.gateway_id.c_str(),
                this->DB_parameter.meter_mac_address.c_str(),
                this->DB_parameter.meter_serial_no.c_str(),
                this->DB_parameter.command, this->DB_parameter.status,
                this->DB_parameter.last_download_time.c_str(),
                this->singleObisData.load_limit.back());
        }

        break;

    case DATA_TYPE_LOAD_STATUS_READ:
    case DATA_TYPE_LOAD_STATUS_WRITE: // Load Connection Read/Write
        this->print_and_log("%s\n",
                            (download_data_type == DATA_TYPE_LOAD_STATUS_READ)
                                ? "Load Connection Read"
                                : "Load Connection Write");
        this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                                   SUCCESS_STATUS, 1);

        // Debug prints for LOAD_STATUS
        this->print_and_log("[DEBUG LOAD_STATUS] request_id: %zu\n",
                            this->DB_parameter.req_id);
        this->print_and_log("[DEBUG LOAD_STATUS] gateway_id: %s\n",
                            this->DB_parameter.gateway_id.c_str());
        this->print_and_log("[DEBUG LOAD_STATUS] meter_mac_address: %s\n",
                            this->DB_parameter.meter_mac_address.c_str());
        this->print_and_log("[DEBUG LOAD_STATUS] meter_serial_number: %s\n",
                            this->DB_parameter.meter_serial_no.c_str());
        this->print_and_log("[DEBUG LOAD_STATUS] is_read_or_write: %u\n",
                            this->DB_parameter.command);
        this->print_and_log("[DEBUG LOAD_STATUS] status: %d\n",
                            this->DB_parameter.status);
        this->print_and_log("[DEBUG LOAD_STATUS] last_download_time: %s\n",
                            this->DB_parameter.last_download_time.c_str());
        this->print_and_log("[DEBUG LOAD_STATUS] load_status: %s\n",
                            this->singleObisData.load_status.empty() ? "EMPTY"
                                                                     : "AVAILABLE");
        if (!this->singleObisData.load_status.empty())
        {
            this->print_and_log("[DEBUG LOAD_STATUS] load_status.back(): %u\n",
                                this->singleObisData.load_status.back());
        }

        if (!this->singleObisData.load_status.empty())
        {
            snprintf(
                query_buf, sizeof(query_buf),
                "INSERT INTO "
                "programmable_parameter_data(request_id,gateway_id,meter_mac_address,"
                "meter_serial_number,is_read_or_write,status,last_download_time,load_"
                "connection) VALUES(%zu,'%s','%s','%s',%u,%d,'%s',%u)",
                this->DB_parameter.req_id, this->DB_parameter.gateway_id.c_str(),
                this->DB_parameter.meter_mac_address.c_str(),
                this->DB_parameter.meter_serial_no.c_str(),
                this->DB_parameter.command, this->DB_parameter.status,
                this->DB_parameter.last_download_time.c_str(),
                this->singleObisData.load_status.back());
        }

        break;

    case DATA_TYPE_ACTION_SCHEDULER_WRITE: // Action Scheduler Write
    case DATA_TYPE_ACTION_SCHEDULER_READ:  // Action Scheduler Read
        this->print_and_log("%s\n",
                            (download_data_type == DATA_TYPE_ACTION_SCHEDULER_READ)
                                ? "Action Scheduler Read"
                                : "Action Scheduler Write");
        this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                                   SUCCESS_STATUS, 1);

        // Debug prints for ACTION_SCHEDULER_READ
        this->print_and_log("[DEBUG ACTION_SCHEDULER] request_id: %zu\n",
                            this->DB_parameter.req_id);
        this->print_and_log("[DEBUG ACTION_SCHEDULER] gateway_id: %s\n",
                            this->DB_parameter.gateway_id.c_str());
        this->print_and_log("[DEBUG ACTION_SCHEDULER] meter_mac_address: %s\n",
                            this->DB_parameter.meter_mac_address.c_str());
        this->print_and_log("[DEBUG ACTION_SCHEDULER] meter_serial_number: %s\n",
                            this->DB_parameter.meter_serial_no.c_str());
        this->print_and_log("[DEBUG ACTION_SCHEDULER] is_read_or_write: %u\n",
                            this->DB_parameter.command);
        this->print_and_log("[DEBUG ACTION_SCHEDULER] status: %d\n",
                            this->DB_parameter.status);
        this->print_and_log("[DEBUG ACTION_SCHEDULER] last_download_time: %s\n",
                            this->DB_parameter.last_download_time.c_str());
        this->print_and_log("[DEBUG ACTION_SCHEDULER] action_scheduler: %s\n",
                            this->singleObisData.scheduler_formatted.c_str());

        snprintf(query_buf, sizeof(query_buf),
                 "INSERT INTO "
                 "programmable_parameter_data(request_id,gateway_id,meter_mac_"
                 "address,meter_serial_number,is_read_or_write,status,last_"
                 "download_time,action_scheduler,real_time_clock) "
                 "VALUES(%zu,'%s','%s','%s',%u,%d,'%s','%s','%s')",
                 this->DB_parameter.req_id, this->DB_parameter.gateway_id.c_str(),
                 this->DB_parameter.meter_mac_address.c_str(),
                 this->DB_parameter.meter_serial_no.c_str(),
                 this->DB_parameter.command, this->DB_parameter.status,
                 this->DB_parameter.last_download_time.c_str(),
                 this->singleObisData.scheduler_formatted.c_str(),
                 this->DB_parameter.last_download_time.c_str());

        break;

        // **COMMANDS 26-30** - No DB insert

        break;
    case DATA_TYPE_METER_FIRMWARE_VERSION_READ:
        this->print_and_log("Meter Firmware Version Read\n");

        break;
    case DATA_TYPE_RF_FIRMWARE_VERSION_READ:
        this->print_and_log("RF Firmware Version Read\n");

        break;

    default:
        this->print_and_log("Unknown ODM download_data_type id: %u\n",
                            download_data_type);
        return true;
    }

    // Safety check: only execute query if buffer is not empty
    if (strlen(query_buf) == 0)
    {
        this->print_and_log(
            "[DB] ⚠️ Query buffer empty for download type %u - skipping DB insert\n",
            download_data_type);
        return true;
    }

    int db_result = execute_query(query_buf); // 0=SUCCESS, non-zero=FAILURE

    if (db_result == 0)
    { // ✅ SUCCESS
        this->print_and_log("[DB] 🗄️ INSERT ✅ | Type=%u | ReqID=%zu\n",
                            download_data_type, this->DB_parameter.req_id);
    }

    else
    { // ✅ FAILURE
        this->print_and_log("[DB] 🗄️ INSERT ❌ | Type=%u \n", download_data_type);
    }
    clear_profile_for_type(download_data_type);
    return true;
}

void Client::clear_profile_for_type(uint8_t download_data_type)
{
    this->print_and_log("[CLEAR PROFILE] Clearing for download type: %u\n",
                        download_data_type);

    switch (download_data_type)
    {
        // 0: Nameplate Profile
    case DATA_TYPE_NP:
        this->name_plate = ODM_NamePlateProfile();
        break;

        // 1: Instantaneous Profile
    case DATA_TYPE_IP:
        this->IP = ODM_InstantaneousProfile();
        break;

        // 2: Billing History Profile
    case DATA_TYPE_BHP:
        this->BH = ODM_BillingProfile();
        break;

        // 3: Daily Load Profile
    case DATA_TYPE_DLP:
        this->DLP = ODM_DailyLoadProfile();
        break;

        // 4: Block Load Profile
    case DATA_TYPE_BLP:
        this->BLP = ODM_BlockLoadProfile();
        break;

        // 5: Tamper Profile (All Events + Summary)
    case DATA_TYPE_ALL_EVENTS:
        this->event_data = EventDataIndex();
        break;
        // 6-12: Event Profiles (Voltage, Current, Power, Transactional, Other,
        // Non-RollOver, Control)
    case DATA_TYPE_VOLTAGE_EVENTS:
    case DATA_TYPE_CURRENT_EVENTS:
    case DATA_TYPE_POWER_EVENTS:
    case DATA_TYPE_TRANSACTIONAL_EVENTS:
    case DATA_TYPE_OTHER_EVENTS:
    case DATA_TYPE_NON_ROLL_OVER_EVENTS:
    case DATA_TYPE_CONTROL_EVENTS:
        this->voltage_event = ODM_VoltageEvent();
        this->current_event = ODM_CurrentEvent();
        this->power_event = ODM_PowerEvent();
        this->transaction_event = ODM_TransactionalEvent();
        this->other_event = ODM_OtherEvent();
        this->non_roll_over_event = ODM_NonRollOverEvent();
        this->control_event = ODM_ControlEvent();
        break;

    case DATA_TYPE_RTC_READ:
    case DATA_TYPE_RTC_WRITE:
    case DATA_TYPE_DEMAND_INTEGRATION_PERIOD_READ:
    case DATA_TYPE_DEMAND_INTEGRATION_PERIOD_READ_WRITE:
    case DATA_TYPE_CAPTURE_PERIOD_READ:
    case DATA_TYPE_CAPTURE_PERIOD_READ_WRITE:
    case DATA_TYPE_LOAD_LIMIT_READ:
    case DATA_TYPE_LOAD_LIMIT_WRITE:
    case DATA_TYPE_LOAD_STATUS_READ:
    case DATA_TYPE_LOAD_STATUS_WRITE:
    case DATA_TYPE_ACTION_SCHEDULER_READ:
    case DATA_TYPE_ACTION_SCHEDULER_WRITE:
        this->singleObisData = ODM_SingleObisData();
        this->pp_write_payload_tail = 0;
        break;

    default:
        this->print_and_log(
            "[CLEAR PROFILE] Unknown type %u - cleared ALL profiles\n",
            download_data_type);
        break;
    }

    this->print_and_log("[CLEAR PROFILE] ✅ Complete for type: %u\n",
                        download_data_type);
}

//(added by Supritha K P)
int Client::init_connection(int val1, int val2, int val3)
{
    this->print_and_log("(%s) -> Client::init_connection called\n",
                        this->gateway_id);
    std::string resume_cmd;
    bool resume_active = false;

    insert_update_hes_nms_sync_time(this->gateway_id, 1);
    this->update_dlms_mqtt_info(this->gateway_id, 0);
    if (this->update_into_gateway_status_info(
            (const uint8_t *)this->pgwid, this->gatewayStatus, this->val1,
            this->val2, this->val3) == FAILURE) //(added by Supritha K P)
    {
        insert_into_gateway_status_info((const uint8_t *)this->pgwid);
    }
    this->insert_into_gateway_connection_log((const uint8_t *)this->pgwid, val1, val2, val3);

    start_activation_timer_thread(); // Start the activation timer thread
    // ✅ NEW: re-sync the timer queue from DB (idempotent, safe to call repeatedly)(added by Amith KN 26/06/26)
    int pending_activations = this->resync_pending_activations_from_db(this->gateway_id, this->activation_queue, this->activation_queue_mutex);
    if (pending_activations == FAILURE)
    {
        this->print_and_log("⚠️ %d pending activations found in DB for gateway %s\n", pending_activations, this->gateway_id);
        pending_activations = 0;
    }
    // Read FUOTA resume configurations with error handling
    try
    {
        this->resume_meter_fuota_config = Utility::readConfig<uint8_t>("HES_config.resume_meter_fuota_enable");
        this->resume_rf_fuota_config = Utility::readConfig<uint8_t>("HES_config.resume_rf_fuota_enable");
    }
    catch (const std::exception &e)
    {
        std::cout << "Config key not found, using default: " << e.what() << std::endl;
        this->resume_meter_fuota_config = 0;
        this->resume_rf_fuota_config = 0;
    }

    if (this->resume_meter_fuota_config)
    {
        if ((this->check_for_meter_fuota_resume(this->gateway_id, this->Meter_FUOTA, this->current_group_id) == SUCCESS) && !this->Meter_FUOTA.empty())
        {
            Meter_Fuota_flag = 1;
            Update_odm_fuota_status_flag(this->gateway_id, 1, 0);
            this->resume_ctx.active = true;
            fuota->process_meter_fuota_queue();
        }
        else if (this->check_for_pending_firmware_reads(this->gateway_id, this->current_group_id) == SUCCESS)
        {
            this->retry_pending_firmware_reads();
        }
    }
    else
    {
        this->print_and_log("⚠️Resume Meter FUOTA is disabled in configuration\n");
    }

    if (pending_activations)
    {
        print_and_log("⚠️ %d pending activations found in DB for gateway %s\n", pending_activations, this->gateway_id);
        return SUCCESS;
    }

    if (this->resume_rf_fuota_config)
    {
        if (this->check_for_fuota_resume(this->gateway_id, resume_cmd, this))
        {
            Update_fuota_status_flag(this->gateway_id, 1);
            std::vector<uint8_t> pending_cmd;
            unsigned char target_mac_address[17] = {0};

            // 1 Priority: Queue
            if (this->dequeue_pending_fuota(pending_cmd))
            {
                // Safely convert binary data to string, ensuring null-termination
                // Check if the data is actually null-terminated
                if (!pending_cmd.empty() && pending_cmd.back() == '\0')
                {
                    // Data is null-terminated, safe to convert
                    resume_cmd.assign(pending_cmd.begin(), pending_cmd.end() - 1);
                }
                else
                {
                    // Data is not null-terminated, add null terminator
                    pending_cmd.push_back('\0');
                    resume_cmd.assign(pending_cmd.begin(), pending_cmd.end() - 1);
                }

                this->print_and_log("(%s) -> Dequeued Resume FUOTA command: %s\n",
                                    this->gateway_id, resume_cmd.c_str());

                // Parse resume command
                std::vector<std::string> parts = split(resume_cmd, ':');

                if (parts.size() >= 7)
                {
                    try
                    {
                        this->request_id = std::stoi(parts[0]);
                        this->print_and_log("(%s) -> Resume request_id: %d\n", this->gateway_id, this->request_id);
                    }
                    catch (const std::exception &e)
                    {
                        this->print_and_log("(%s) -> WARNING: Failed to parse request_id: %s\n", this->gateway_id, e.what());
                    }

                    // Get firmware path from parts[5]
                    if (parts.size() > 5)
                    {
                        this->firmware_path = parts[5];
                        this->print_and_log("(%s) -> Resume firmware_path: %s\n", this->gateway_id, this->firmware_path.c_str());
                    }

                    // Get firmware filename from parts[6]
                    if (parts.size() > 6 && !parts[6].empty())
                    {
                        this->firmware_filename = parts[6];
                        fuota->resume_file_name = parts[6];
                        this->print_and_log("(%s) -> Resume FUOTA file name: %s\n", this->gateway_id, fuota->resume_file_name.c_str());
                    }

                    // Parse hop_count and primary_path from parts[3]
                    // Example: "1.3CC1F601A35355883CC1F601A3535435"

                    if (parts.size() > 3 && !parts[3].empty())
                    {
                        try
                        {
                            std::string hop_part = parts[3];
                            size_t dot_pos = hop_part.find('.');

                            if (dot_pos != std::string::npos)
                            {
                                int parsed_hop = std::stoi(hop_part.substr(0, dot_pos));
                                std::string full_path = hop_part.substr(dot_pos + 1);

                                // 🔥 Extract only PRIMARY route (before ';')
                                size_t semi = full_path.find(';');
                                std::string parsed_path = (semi != std::string::npos) ? full_path.substr(0, semi) : full_path;
                                {
                                    // 🔐 Protect shared data in multithreaded environment
                                    std::lock_guard<std::mutex> lock(this->path_mutex);

                                    this->hop_count = parsed_hop;
                                    this->primary_path = parsed_path;
                                }

                                this->print_and_log("(%s) -> Resume hop_count: %d, primary_path: %s\n", this->gateway_id, this->hop_count, this->primary_path.c_str());
                                fuota->prepare_target_route_from_primary();

                                // Restore alternate routes from the resume command so timeout-based retries
                                // can use them after reconnect even when the request is resumed later.
                                fuota->store_alternate_path(hop_part);
                                if (fuota->alternate_hop_count <= 0 && fuota->primary_hop_count > 1)
                                {
                                    this->print_and_log("(%s) -> [RESUME] No alternates restored from resume command; will rely on DB fetch if available\n", this->gateway_id);
                                }
                                else
                                {
                                    this->print_and_log("(%s) -> [RESUME] Restored %d alternate route entries for resume request\n", this->gateway_id, (int)fuota->alternate_paths.size());
                                }
                            }
                            else
                            {
                                this->print_and_log("(%s) -> WARNING: Invalid hop format (no dot found)\n", this->gateway_id);
                            }
                        }
                        catch (const std::exception &e)
                        {
                            this->print_and_log("(%s) -> WARNING: Failed to parse hop_count: %s\n", this->gateway_id, e.what());
                        }
                    }

                    // Initiate Resume FUOTA - retry logic handled in fuota.cpp
                    // process_rf_fuota_data()
                    this->print_and_log("(%s) -> ⏳ Initiating Resume FUOTA (retry/state "
                                        "logic in FUOTA state machine)\n",
                                        this->gateway_id);

                    // **CRITICAL (13022026)**: Create and switch to request context for
                    // resume FUOTA This ensures current_active_request_id is set before
                    // ondemand_fuota_update_status() is called
                    FuotaRequestContext *resume_ctx =
                        fuota->create_request_context(this->request_id);
                    if (!resume_ctx)
                    {
                        this->print_and_log("(%s) -> [ERROR] Failed to create request "
                                            "context for resume request_id=%d\n",
                                            this->gateway_id, this->request_id);
                    }
                    else
                    {
                        fuota->switch_to_request(this->request_id);
                        this->print_and_log("(%s) -> [RESUME] Switched to request context "
                                            "for request_id=%d\n",
                                            this->gateway_id, this->request_id);
                    }

                    int ret = fuota->resume_rf_fuota_pending_state_process(
                        (unsigned char *)this->gateway_id, target_mac_address,
                        this->request_id, this->firmware_path, this->firmware_filename);
                    this->print_and_log("(%s) -> Resume FUOTA process returned: %d\n",
                                        this->gateway_id, ret);
                    if (ret == SUCCESS)
                    {
                        this->print_and_log(
                            "(%s) -> Resume FUOTA process initiated successfully\n",
                            this->gateway_id);
                        resume_active = true; // Assume active until FUOTA FSM confirms state
                        return RESUME_FUOTA;
                    }
                    else
                    {
                        this->print_and_log(
                            "(%s) -> WARNING: Resume FUOTA process initiation failed (check "
                            "FUOTA logs for details)\n",
                            this->gateway_id);
                        resume_active = false;
                    }
                }
                else
                {
                    this->print_and_log("(%s) -> WARNING: Invalid Resume FUOTA command "
                                        "format (expected 7+ parts, got %zu)\n",
                                        this->gateway_id, parts.size());
                    resume_active = false;
                }
            }
            else
            {
                this->print_and_log(
                    "(%s) -> Resume FUOTA queued but no pending command to dequeue\n",
                    this->gateway_id);
                resume_active = false;
            }
        }
    }
    else
    {
        this->print_and_log("⚠️ Resume RF FUOTA is disabled in configuration\n");
    }

    // Continue with normal initialization regardless of Resume FUOTA outcome
    // (non-fatal) However, if Resume FUOTA is active (state machine not IDLE),
    // skip network-modifying operations
    this->print_and_log("(%s) -> Proceeding with normal initialization flow\n", this->gateway_id);

    if (fuota && fuota->resume_fuota_flag)
    {
        // If FUOTA FSM is in any active state other than IDLE, treat resume as
        // active
        if (fuota->ondemand_fuota_state != FUOTA_STATE::IDLE)
        {
            resume_active = true;
        }
    }

    if (resume_active)
    {
        this->print_and_log("(%s) -> ⚠️ Resume FUOTA active (state=%d) - deferring path fetch and network init to avoid interference\n", this->gateway_id, (int)fuota->ondemand_fuota_state);
    }
    else
    {
        Update_fuota_status_flag(this->gateway_id, 0); // Reset FUOTA status flag in DB if no active resume(10/07/2026)
        this->print_and_log("(%s) -> No active Resume FUOTA - performing full initialization\n",
                            this->gateway_id);
        // clear any existing FUOTA status to avoid stale state issues on fresh init
        // Normal initialization flow (no active Resume FUOTA)
        if (fetch_path_record_from_src_route_network_db(this->gateway_id) ==
            FAILURE)
        {
            this->print_and_log(
                "(%s) -> Failed to fetch path record from src route network db\n",
                this->gateway_id);
        }

        if (this->check_for_unsilenced_nodes(this->gateway_id) == SUCCESS)
        {
            if (this->unsilence_network() ==
                (bool)FAILURE) // Read NP data from DB at initial connection
            {
                insert_update_hes_nms_sync_time(this->gateway_id, 0);
                return FAILURE;
            }
        }

        if (this->is_NP_data_available(this->gateway_id) == SUCCESS)
        {

            if (this->pull_NP_at_init_con() ==
                FAILURE) // Read NP data from DB at initial connection
            {
                insert_update_hes_nms_sync_time(this->gateway_id, 0);
                return FAILURE;
            }
        }
        if (this->check_for_scalar_profile(this->gateway_id))
        {
            if (this->pull_scalar_profile() == FAILURE)
            {
                insert_update_hes_nms_sync_time(this->gateway_id, 0);
                return FAILURE;
            }
        }
        if (pull_billing_metadata_for_all_nodes() == FAILURE)
        {
            insert_update_hes_nms_sync_time(this->gateway_id, 0);
            return FAILURE;
        }
    }

    while (!pathSrcRouteQueue.empty())
    {
        pathSrcRouteQueue.pop();
    }
    while (!hesATPathQueue.empty())
    {
        hesATPathQueue.pop();
    }
    insert_update_hes_nms_sync_time(this->gateway_id, 0);
    this->print_and_log(
        "(%s) -> Client::init_connection completed successfully\n",
        this->gateway_id);
    return SUCCESS;
}

int Client::pull_billing_metadata_for_all_nodes(void)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::queue<silenceND> temp_queue = MySqlDatabase::pathSrcRouteQueue;

    if (temp_queue.empty())
    {
        this->print_and_log("%s: queue is empty, nothing to process\n",
                            __FUNCTION__);
        return SUCCESS;
    }

    int total_success = 0;
    int total_failure = 0;
    int total_skipped = 0;

    while (!temp_queue.empty())
    {
        silenceND &node = temp_queue.front();

        // ── Gateway / flag guard ──────────────────────────────────────────
        if (this->gatewayStatus == DISCONNECTED ||
            ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("%s: gateway disconnected or flag set — exiting\n",
                                __FUNCTION__);
            return FAILURE;
        }

        // ── FIX: meter_mac_address is already ASCII hex — direct copy ─────
        // meter_mac_address vector contains ASCII chars e.g. {'3','C','C','1',...}
        // Just null-terminate and use directly — NO conversion needed
        char mac_hex[17] = {0};
        size_t mac_copy_len = std::min(node.meter_mac_address.size(), (size_t)16);
        memcpy(mac_hex, node.meter_mac_address.data(), mac_copy_len);
        mac_hex[16] = '\0';

        memcpy(this->target_mac_address, mac_hex, 16);
        this->target_mac_address[16] = '\0';

        // ── FIX: path_record is already ASCII hex — direct copy ───────────
        // path_record vector contains ASCII chars e.g. {'A','3','5','3',...}
        // Just null-terminate and use directly — NO conversion needed
        size_t path_copy_len = std::min(node.path_record.size(), (size_t)64);
        std::string safe_path(reinterpret_cast<const char *>(
                                  node.path_record.data()),
                              path_copy_len);

        this->print_and_log("%s: MAC=%s path=%s hop_count=%d\n",
                            __FUNCTION__, mac_hex,
                            safe_path.c_str(), node.hop_count);

        // ── Check if dlms_billing_metadata already exists ─────────────────
        if (is_billing_metadata_available(mac_hex,
                                          this->gateway_id) == true)
        {
            this->print_and_log("%s: billing metadata already present for"
                                " MAC=%s — skipping\n",
                                __FUNCTION__, mac_hex);
            total_skipped++;
            temp_queue.pop();
            continue;
        }

        this->print_and_log("%s: billing metadata not found for MAC=%s"
                            " — pulling...\n",
                            __FUNCTION__, mac_hex);

        // ── Frame billing metadata command ────────────────────────────────
        const uint8_t dlms_cmd[] = {0x2B, 0x07, 0x00, 0x0E, 0x02, 0x01, 0x00, 0x43};
        uint8_t *tx_buffer = this->frame_pmesh_dlms_cmd(
            (uint8_t *)safe_path.c_str(),
            node.hop_count,
            dlms_cmd,
            sizeof(dlms_cmd));

        if (!tx_buffer)
        {
            this->print_and_log("%s: frame command failed for MAC=%s\n",
                                __FUNCTION__, mac_hex);
            temp_queue.pop();
            continue;
        }

        int tx_length = tx_buffer[1] + 1;

        // ── Transmit and validate ─────────────────────────────────────────
        int ret = this->transmit_command_and_validate_response(
            tx_buffer, tx_length, RETRY_COUNT_4);

        delete[] tx_buffer;

        if (ret == SUCCESS)
        {
            this->print_and_log("%s: billing metadata pulled successfully"
                                " for MAC=%s\n",
                                __FUNCTION__, mac_hex);
            total_success++;
        }
        else
        {
            this->print_and_log("%s: transmit failed for MAC=%s"
                                " gateway_status=%d\n",
                                __FUNCTION__, mac_hex, this->gatewayStatus);

            if (this->gatewayStatus == DISCONNECTED)
            {
                this->print_and_log("%s: gateway disconnected — exiting\n",
                                    __FUNCTION__);
                return FAILURE;
            }

            total_failure++;
        }

        temp_queue.pop();
    }

    this->print_and_log("%s complete: success=%d failure=%d skipped=%d\n",
                        __FUNCTION__, total_success, total_failure, total_skipped);
    return SUCCESS;
}

int Client::parse_billing_history_metadata(const uint8_t *data, size_t length)
{
    this->print_and_log("%s start length=%zu\n", __FUNCTION__, length);

    // ── Minimum length check ──────────────────────────────────────────────
    if (!data || length < 22)
    {
        this->print_and_log("%s: payload too short (%zu < 22)\n",
                            __FUNCTION__, length);
        return FAILURE;
    }

    // ── Extract current_entries (bytes 14–17, big-endian) ─────────────────
    uint32_t current_entries = ((uint32_t)data[17] << 24) |
                               ((uint32_t)data[18] << 16) |
                               ((uint32_t)data[19] << 8) |
                               ((uint32_t)data[20]);

    // ── Extract total_entries (bytes 18–21, big-endian) ───────────────────
    uint32_t total_entries = ((uint32_t)data[21] << 24) |
                             ((uint32_t)data[22] << 16) |
                             ((uint32_t)data[23] << 8) |
                             ((uint32_t)data[24]);

    this->print_and_log("%s: current_entries=%u total_entries=%u\n",
                        __FUNCTION__, current_entries, total_entries);

    // ── Sanity check ──────────────────────────────────────────────────────
    if (current_entries > total_entries)
    {
        this->print_and_log("%s: WARNING current_entries(%u) > total_entries(%u)\n",
                            __FUNCTION__, current_entries, total_entries);
    }
    if (total_entries > 0)
    {
        total_entries--;   // Adjust total_entries to represent max index (0-based)
        current_entries--; // Adjust current_entries to represent count of entries (0-based)
    }

    // ── Insert / Update dlms_billing_metadata ─────────────────────────────
    char query_buf[512] = {0};

    snprintf(query_buf, sizeof(query_buf),
             "INSERT INTO dlms_billing_metadata "
             "(gateway_id, meter_mac_address, current_entries, total_entries, last_update_time) "
             "VALUES ('%s', '%s', %u, %u, NOW()) "
             "ON DUPLICATE KEY UPDATE "
             "current_entries  = VALUES(current_entries), "
             "total_entries    = VALUES(total_entries), "
             "last_update_time = NOW();",
             this->gateway_id,
             this->target_mac_address,
             current_entries,
             total_entries);

    if (execute_query(query_buf) != 0)
    {
        this->print_and_log("%s: DB insert/update failed for mac=%s\n",
                            __FUNCTION__, this->target_mac_address);
        return FAILURE;
    }

    this->print_and_log("%s: DB insert/update success mac=%s gw=%s "
                        "current=%u total=%u\n",
                        __FUNCTION__,
                        this->target_mac_address,
                        this->gateway_id,
                        current_entries,
                        total_entries);

    // ── Pages needed for billing history pull ─────────────────────────────
    uint32_t pages_to_pull = (current_entries + 9) / 10;
    this->print_and_log("%s: billing pages needed = %u\n",
                        __FUNCTION__, pages_to_pull);

    return SUCCESS;
}

uint8_t *Client::frame_pmesh_dlms_cmd(const uint8_t *path,
                                      uint8_t hop_count,
                                      const uint8_t *dlms_cmd,
                                      uint8_t dlms_cmd_len)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // ── Validate inputs ───────────────────────────────────────────────────
    if (!path)
    {
        this->print_and_log("%s: invalid path or hop_count\n", __FUNCTION__);
        return nullptr;
    }

    if (!dlms_cmd || dlms_cmd_len == 0)
    {
        this->print_and_log("%s: invalid dlms_cmd or dlms_cmd_len\n", __FUNCTION__);
        return nullptr;
    }

    // ── Validate total size ───────────────────────────────────────────────
    size_t data_needed = ((hop_count == 0) ? 4 : hop_count * 4) + dlms_cmd_len;
    if (data_needed > 128)
    {
        this->print_and_log("%s: data too large %zu > 128\n",
                            __FUNCTION__, data_needed);
        return nullptr;
    }

    // ── Log ───────────────────────────────────────────────────────────────
    size_t dest_ascii_len = (hop_count == 0) ? 4 : hop_count * 4 * 2;
    std::string safe_dest((const char *)path, dest_ascii_len);
    this->print_and_log("%s [PATH]=%s [HOP_COUNT]=%d [DLMS_LEN]=%d\n",
                        __FUNCTION__, safe_dest.c_str(), hop_count, dlms_cmd_len);

    // ── Build on stack ────────────────────────────────────────────────────
    PMESHQuerycmd query_cmd{};

    query_cmd.start_byte = HES_OTA_CMD_START_BYTE;
    query_cmd.cmd_type = MESH_DATA_QUERY;

    // ── PAN ID ────────────────────────────────────────────────────────────
    std::array<char, 8> panid_bytes{};
    std::copy(this->PAN_ID, this->PAN_ID + 4, panid_bytes.begin() + 4);
    Utility::convert_asc_hex_string_to_bytes(query_cmd.panid,
                                             (uint8_t *)panid_bytes.data(), 16);

    // ── Source address ────────────────────────────────────────────────────
    Utility::convert_asc_hex_string_to_bytes(query_cmd.src_addr,
                                             (uint8_t *)this->Source_ID, 16);

    query_cmd.router_index = 0x00;
    query_cmd.no_of_routers = hop_count;

    // ── Path entries ──────────────────────────────────────────────────────
    this->print_and_log("%s: before path conversion\n", __FUNCTION__);
    Utility::convert_asc_hex_string_to_bytes(query_cmd.data, path,
                                             (hop_count == 0) ? 4 : hop_count * 4);
    this->print_and_log("%s: after path conversion\n", __FUNCTION__);

    // ── Append DLMS command after path ────────────────────────────────────
    memcpy(query_cmd.data + ((hop_count == 0) ? 4 : hop_count * 4), dlms_cmd, dlms_cmd_len);

    // ── Packet length ─────────────────────────────────────────────────────
    query_cmd.length = PMESH_HOPCNT_INDX + ((hop_count == 0) ? 4 : hop_count * 4) + dlms_cmd_len;

    // ── Copy to heap ──────────────────────────────────────────────────────
    uint8_t *pkt = new uint8_t[sizeof(PMESHQuerycmd)]();
    if (!pkt)
    {
        this->print_and_log("%s: allocation failed\n", __FUNCTION__);
        return nullptr;
    }

    memcpy(pkt, &query_cmd, sizeof(PMESHQuerycmd));

    this->print_and_log("%s: packet length=%d hop_count=%d dlms_cmd_len=%d\n",
                        __FUNCTION__, query_cmd.length, hop_count, dlms_cmd_len);
    return pkt;
}

int Client::parse_instantaneous_scalar_profile(const OtaCmdResponse *response)
{
    uint8_t record_count = response->data[8];
    uint8_t next_page_status = response->data[7];
    uint8_t offset = 9;

    this->print_and_log("parse_instantaneous_profile: %u records\n",
                        record_count);

    // Parse each record
    for (uint8_t i = 0; i < record_count; ++i)
    {
        uint8_t index_byte = response->data[offset];
        const uint8_t *obis_raw = response->data + offset + 1;
        uint8_t scalar_status = response->data[offset + 1 + 6];
        std::string obis_str = obis_to_string(obis_raw);

        // Store OBIS code (always)
        this->Profiles.IP.obis_codes[index_byte] = obis_str;

        if (scalar_status == 0x86)
        {
            this->print_and_log("[IP] Got Scalar status(0x86), index %u ❌: %s\n",
                                index_byte, obis_str.c_str());
            this->manufacture_details[{"0100", index_byte}] = 0;

            // Store empty values for invalid status
            this->Profiles.IP.scalar[index_byte] = {DLMSValue()};
            this->Profiles.IP.unit[index_byte] = {DLMSValue()};
            this->Profiles.IP.scalar_type[index_byte] = {DLMSValue()};
            this->Profiles.IP.unit_type[index_byte] = {DLMSValue()};
            offset += 8;
            continue;
        }

        const dlms_rxd_dlms_obis_payload *p =
            reinterpret_cast<const dlms_rxd_dlms_obis_payload *>(response->data +
                                                                 offset);

        // Create DLMSValue objects (type-safe)
        DLMSValue scalar, unit, scalar_type_val, unit_type_val;

        scalar.setInt8(p->scalar_value);

        unit.setInt8(p->unit_value);

        scalar_type_val.setInt8(p->scalar_data_type);

        unit_type_val.setInt8(p->unit_data_type);

        // ✅ REPLACE (not push_back!)
        this->Profiles.IP.scalar[index_byte] = {scalar};
        this->Profiles.IP.unit[index_byte] = {unit};
        this->Profiles.IP.scalar_type[index_byte] = {scalar_type_val};
        this->Profiles.IP.unit_type[index_byte] = {unit_type_val};

        if (this->Profiles.IP.unit.count(index_byte))
        {
            const auto &stored_unit_vec = this->Profiles.IP.unit[index_byte];
            const auto &stored_scalar_vec = this->Profiles.IP.scalar[index_byte];
            const auto &stored_scalar_type_vec =
                this->Profiles.IP.scalar_type[index_byte];
            const auto &stored_unit_type_vec =
                this->Profiles.IP.unit_type[index_byte];

            if (!stored_unit_vec.empty() && !stored_scalar_vec.empty())
            {
                this->print_and_log(
                    "[STORED✓] Idx[%u]: scalar[%s] unit[%s] OBIS[%s] scaler_type[%s] "
                    "unit_type[%s]\n",
                    index_byte, stored_scalar_vec[0].to_string().c_str(),
                    stored_unit_vec[0].to_string().c_str(), obis_str.c_str(),
                    stored_scalar_type_vec[0].to_string().c_str(),
                    stored_unit_type_vec[0].to_string().c_str());
            }
        }

        offset += sizeof(dlms_rxd_dlms_obis_payload);
    }

    // Database storage (ONLY when complete)
    if (next_page_status == 0x00)
    {
        for (const auto &[index, unit_vec] : this->Profiles.IP.unit)
        {
            if (!unit_vec.empty())
            {
                this->print_and_log("Final IP: Index %d Unit=%s\n", index,
                                    unit_vec[0].to_string().c_str());
            }
        }
        store_scalar_profile_db(1, this->Profiles.IP);

        // Clear dynamic data
        // Clear
        this->Profiles.IP = ScalarProfile_init{}; // ✅ Reset entire struct
        this->meter_phase = 0;
    }

    return SUCCESS;
}

void Client::store_scalar_profile_db(uint8_t profile_name,
                                     const ScalarProfile_init &profile)
{
    char query_buffer[2048];

    // check if data is present in database
    if (check_for_scaler_before_insert(this->meter_manufacture_name.c_str(),
                                       this->meter_fw_version.c_str(),
                                       profile_name) == SUCCESS)
    {
        return;
    }

    //  Iterate through ACTUAL map keys (not sequential indices)
    for (const auto &[index_byte, scalar_vec] : profile.scalar)
    {
        // Check existence before access
        if (profile.unit.find(index_byte) == profile.unit.end() ||
            profile.unit.at(index_byte).empty())
        {
            this->print_and_log("Missing unit data for index %d\n", index_byte);
            continue;
        }

        const auto &unit_vec = profile.unit.at(index_byte);
        const DLMSValue &scalar = scalar_vec[0];
        const DLMSValue &unit = unit_vec[0];

        //  Get data types from dedicated maps (priority)
        int8_t scalar_data_type_int = 0;
        int8_t unit_data_type_int = 0;

        if (profile.scalar_type.count(index_byte) &&
            !profile.scalar_type.at(index_byte).empty())
        {
            scalar_data_type_int = profile.scalar_type.at(index_byte)[0].int8Value;
        }
        if (profile.unit_type.count(index_byte) &&
            !profile.unit_type.at(index_byte).empty())
        {
            unit_data_type_int = profile.unit_type.at(index_byte)[0].int8Value;
        }

        std::string obis_str = profile.obis_codes.count(index_byte)
                                   ? profile.obis_codes.at(index_byte)
                                   : "UNKNOWN";

        //  Attribute ID mapping
        char attr_id[5];
        uint16_t attr_id_value = 0x0100; // Default IP
        switch (profile_name)
        {
        case 1:
            attr_id_value = 0x0100;
            break;
        case 2:
            attr_id_value = 0x0200;
            break;
        case 3:
            attr_id_value = 0x0300;
            break;
        case 4:
            attr_id_value = 0x0400;
            break;
        }
        snprintf(attr_id, sizeof(attr_id), "%04X", attr_id_value);

        // Step 1: OBIS
        snprintf(query_buffer, sizeof(query_buffer),
                 "INSERT INTO dlms_attributes (obis_code, attribute_id) VALUES "
                 "('%s','%s') "
                 "ON DUPLICATE KEY UPDATE obis_code='%s'",
                 obis_str.c_str(), attr_id, obis_str.c_str());

        this->execute_query(query_buffer);

        memset(query_buffer, 0, sizeof(query_buffer));

        // Step 2: Attributes (FIXED unit value!)
        snprintf(
            query_buffer, sizeof(query_buffer),
            "INSERT INTO meter_supported_attributes "
            "(manufacturer_name,meter_supported_index,meter_type,attribute_id,"
            "scalar_data_type,scalar_value,unit_data_type,unit_value,firmware_"
            "version) "
            "VALUES ('%s','%d','%d','%s','%d','%s','%d','%s','%s') "
            "ON DUPLICATE KEY UPDATE "
            "scalar_data_type=VALUES(scalar_data_type),scalar_value=VALUES(scalar_"
            "value),"
            "unit_data_type=VALUES(unit_data_type),unit_value=VALUES(unit_value),"
            "firmware_version=VALUES(firmware_version)",
            this->meter_manufacture_name.c_str(), (int)index_byte,
            this->meter_phase, attr_id, scalar_data_type_int,
            scalar.to_string().c_str(), unit_data_type_int,
            unit.to_string().c_str(), this->meter_fw_version.c_str());

        if (this->execute_query(query_buffer) == SUCCESS)
        {
            this->print_and_log("✅ Profile %d Index %d: scalar=%s unit=%s\n",
                                profile_name, (int)index_byte,
                                scalar.to_string().c_str(), unit.to_string().c_str());
        }
    }
}

static std::string obis_to_string(const unsigned char *obis)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u.%u.%u", obis[0], obis[1],
                  obis[2], obis[3], obis[4], obis[5]);
    return std::string(buf);
}

int Client::parse_billing_scalar_profile(const OtaCmdResponse *response)
{
    uint8_t record_count = response->data[8];
    uint8_t next_page_status = response->data[7];
    uint8_t offset = 9;

    this->print_and_log("parse_billing_profile: %u records\n", record_count);

    // DYNAMIC: No fixed-size vectors or bounds checking needed

    // Parse each record
    for (uint8_t i = 0; i < record_count; ++i)
    {
        uint8_t index_byte = response->data[offset];
        const uint8_t *obis_raw = response->data + offset + 1;
        uint8_t scalar_status = response->data[offset + 1 + 6];
        std::string obis_str = obis_to_string(obis_raw);

        // Store OBIS code (always)
        this->Profiles.BH.obis_codes[index_byte] = obis_str;

        if (scalar_status == 0x86)
        {
            this->print_and_log("[BH] Got Scalar status(0x86), index %u ❌: %s\n",
                                index_byte, obis_str.c_str());

            // Store empty values for invalid status
            this->Profiles.BH.scalar[index_byte] = {DLMSValue()};
            this->Profiles.BH.unit[index_byte] = {DLMSValue()};
            this->Profiles.BH.scalar_type[index_byte] = {DLMSValue()};
            this->Profiles.BH.unit_type[index_byte] = {DLMSValue()};
            offset += 8;
            continue;
        }

        const dlms_rxd_dlms_obis_payload *p =
            reinterpret_cast<const dlms_rxd_dlms_obis_payload *>(response->data +
                                                                 offset);

        // Create DLMSValue objects (type-safe)
        DLMSValue scalar, unit, scalar_type_val, unit_type_val;

        scalar.setInt8(p->scalar_value);

        scalar_type_val.setInt8(p->scalar_data_type);

        unit.setInt8(p->unit_value);

        unit_type_val.setInt8(p->unit_data_type);

        // DYNAMIC STORAGE: No bounds check, auto-grows
        this->Profiles.BH.scalar[index_byte] = {scalar};
        this->Profiles.BH.unit[index_byte] = {unit};
        this->Profiles.BH.scalar_type[index_byte] = {scalar_type_val};
        this->Profiles.BH.unit_type[index_byte] = {unit_type_val};

        if (this->Profiles.BH.unit.count(index_byte))
        {
            const auto &stored_unit_vec = this->Profiles.BH.unit[index_byte];
            const auto &stored_scalar_vec = this->Profiles.BH.scalar[index_byte];
            const auto &stored_scalar_type_vec =
                this->Profiles.BH.scalar_type[index_byte];
            const auto &stored_unit_type_vec =
                this->Profiles.BH.unit_type[index_byte];

            if (!stored_unit_vec.empty() && !stored_scalar_vec.empty())
            {
                this->print_and_log(
                    "[STORED✓] Idx[%u]: scalar[%s] unit[%s] OBIS[%s] scaler_type[%s] "
                    "unit_type[%s]\n",
                    index_byte, stored_scalar_vec[0].to_string().c_str(),
                    stored_unit_vec[0].to_string().c_str(), obis_str.c_str(),
                    stored_scalar_type_vec[0].to_string().c_str(),
                    stored_unit_type_vec[0].to_string().c_str());
            }
        }

        offset += sizeof(dlms_rxd_dlms_obis_payload);
    }

    // Database storage (ONLY when complete)
    if (next_page_status == 0x00)
    {
        store_scalar_profile_db(
            2, this->Profiles.BH); // Same function, different profile name

        // Clear dynamic data
        this->Profiles.BH = ScalarProfile_init{}; // ✅ Reset entire struct
        this->meter_phase = 0;
    }

    this->print_and_log("parse_billing_profile complete\n");
    return SUCCESS;
}

int Client::parse_daily_load_scalar_profile(const OtaCmdResponse *response)
{
    uint8_t record_count = response->data[8];
    uint8_t next_page_status = response->data[7];
    uint8_t offset = 9;

    this->print_and_log("parse_daily_load_profile: %u records\n", record_count);

    // DYNAMIC: No fixed-size vectors or bounds checking needed

    // Parse each record
    for (uint8_t i = 0; i < record_count; ++i)
    {
        uint8_t index_byte = response->data[offset];
        const uint8_t *obis_raw = response->data + offset + 1;
        uint8_t scalar_status = response->data[offset + 1 + 6];
        std::string obis_str = obis_to_string(obis_raw);

        // Store OBIS code (always)
        this->Profiles.DLP.obis_codes[index_byte] = obis_str;

        if (scalar_status == 0x86)
        {
            this->print_and_log("[DLP] Got Scalar status(0x86), index %u ❌: %s\n",
                                index_byte, obis_str.c_str());

            // Store empty values for invalid status
            this->Profiles.DLP.scalar[index_byte] = {DLMSValue()};
            this->Profiles.DLP.unit[index_byte] = {DLMSValue()};
            this->Profiles.DLP.scalar_type[index_byte] = {DLMSValue()};
            this->Profiles.DLP.unit_type[index_byte] = {DLMSValue()};

            offset += 8;
            continue;
        }

        const dlms_rxd_dlms_obis_payload *p =
            reinterpret_cast<const dlms_rxd_dlms_obis_payload *>(response->data +
                                                                 offset);

        // Create DLMSValue objects (type-safe)
        DLMSValue scalar, unit, scalar_type_val, unit_type_val;

        scalar.setInt8(p->scalar_value);

        scalar_type_val.setInt8(p->scalar_data_type);

        unit.setInt8(p->unit_value);

        unit_type_val.setInt8(p->unit_data_type);

        this->print_and_log("[DLP] Parsed index %u: scalar_value=%d (type %d), "
                            "unit_value=%d (type %d)\n",
                            index_byte, p->scalar_value, p->scalar_data_type,
                            p->unit_value, p->unit_data_type);

        // DYNAMIC STORAGE: No bounds check, auto-grows
        this->Profiles.DLP.scalar[index_byte] = {scalar};
        this->Profiles.DLP.unit[index_byte] = {unit};
        this->Profiles.DLP.scalar_type[index_byte] = {scalar_type_val};
        this->Profiles.DLP.unit_type[index_byte] = {unit_type_val};

        if (this->Profiles.DLP.unit.count(index_byte))
        {
            const auto &stored_unit_vec = this->Profiles.DLP.unit[index_byte];
            const auto &stored_scalar_vec = this->Profiles.DLP.scalar[index_byte];
            const auto &stored_scalar_type_vec =
                this->Profiles.DLP.scalar_type[index_byte];
            const auto &stored_unit_type_vec =
                this->Profiles.DLP.unit_type[index_byte];

            if (!stored_unit_vec.empty() && !stored_scalar_vec.empty())
            {
                this->print_and_log(
                    "[STORED✓] Idx[%u]: scalar[%s] unit[%s] OBIS[%s] scaler_type[%s] "
                    "unit_type[%s]\n",
                    index_byte, stored_scalar_vec[0].to_string().c_str(),
                    stored_unit_vec[0].to_string().c_str(), obis_str.c_str(),
                    stored_scalar_type_vec[0].to_string().c_str(),
                    stored_unit_type_vec[0].to_string().c_str());
            }
        }

        offset += sizeof(dlms_rxd_dlms_obis_payload);
    }

    // Database storage (ONLY when complete)
    if (next_page_status == 0x00)
    {
        store_scalar_profile_db(3, this->Profiles.DLP);

        // Clear dynamic data
        this->Profiles.DLP = ScalarProfile_init{}; // ✅ Reset entire struct
        this->meter_phase = 0;
    }

    return SUCCESS;
}

int Client::parse_block_load_scalar_profile(const OtaCmdResponse *response)
{
    uint8_t record_count = response->data[8];
    uint8_t next_page_status = response->data[7];
    uint8_t offset = 9;

    this->print_and_log("parse_block_load_profile: %u records\n", record_count);

    // DYNAMIC: No fixed-size vectors or bounds checking needed

    // Parse each record
    for (uint8_t i = 0; i < record_count; ++i)
    {
        uint8_t index_byte = response->data[offset];
        const uint8_t *obis_raw = response->data + offset + 1;
        uint8_t scalar_status = response->data[offset + 1 + 6];
        std::string obis_str = obis_to_string(obis_raw);

        // Store OBIS code (always)
        this->Profiles.BLP.obis_codes[index_byte] = obis_str;

        if (scalar_status == 0x86)
        {
            this->print_and_log("[BLP] Got Scalar status(0x86), index %u ❌: %s\n",
                                index_byte, obis_str.c_str());

            // Store empty values for invalid status
            this->Profiles.BLP.scalar[index_byte] = {DLMSValue()};
            this->Profiles.BLP.unit[index_byte] = {DLMSValue()};
            this->Profiles.BLP.scalar_type[index_byte] = {DLMSValue()};
            this->Profiles.BLP.unit_type[index_byte] = {DLMSValue()};
            offset += 8;
            continue;
        }

        const dlms_rxd_dlms_obis_payload *p =
            reinterpret_cast<const dlms_rxd_dlms_obis_payload *>(response->data +
                                                                 offset);

        // Create DLMSValue objects (type-safe)
        DLMSValue scalar, unit, scalar_type_val, unit_type_val;

        scalar.setInt8(p->scalar_value);

        scalar_type_val.setInt8(p->scalar_data_type);

        unit.setInt8(p->unit_value);

        unit_type_val.setInt8(p->unit_data_type);

        this->print_and_log("[BLP] Parsed index %u: scalar_value=%d (type %d), "
                            "unit_value=%d (type %d)\n",
                            index_byte, p->scalar_value, p->scalar_data_type,
                            p->unit_value, p->unit_data_type);

        // DYNAMIC STORAGE: No bounds check, auto-grows
        this->Profiles.BLP.scalar[index_byte] = {scalar};
        this->Profiles.BLP.unit[index_byte] = {unit};
        this->Profiles.BLP.scalar_type[index_byte] = {scalar_type_val};
        this->Profiles.BLP.unit_type[index_byte] = {unit_type_val};

        if (this->Profiles.BLP.unit.count(index_byte))
        {
            const auto &stored_unit_vec = this->Profiles.BLP.unit[index_byte];
            const auto &stored_scalar_vec = this->Profiles.BLP.scalar[index_byte];
            const auto &stored_scalar_type_vec =
                this->Profiles.BLP.scalar_type[index_byte];
            const auto &stored_unit_type_vec =
                this->Profiles.BLP.unit_type[index_byte];

            if (!stored_unit_vec.empty() && !stored_scalar_vec.empty())
            {
                this->print_and_log(
                    "[STORED✓] Idx[%u]: scalar[%s] unit[%s] OBIS[%s] scaler_type[%s] "
                    "unit_type[%s]\n",
                    index_byte, stored_scalar_vec[0].to_string().c_str(),
                    stored_unit_vec[0].to_string().c_str(), obis_str.c_str(),
                    stored_scalar_type_vec[0].to_string().c_str(),
                    stored_unit_type_vec[0].to_string().c_str());
            }
        }

        offset += sizeof(dlms_rxd_dlms_obis_payload);
    }

    // Database storage (ONLY when complete)
    if (next_page_status == 0x00)
    {
        store_scalar_profile_db(4, this->Profiles.BLP);

        // Clear dynamic data
        this->Profiles.BLP = ScalarProfile_init{}; // ✅ Reset entire struct
        this->meter_phase = 0;
    }

    return SUCCESS;
}

int Client::pull_parameter_config_for_a_meter(uint8_t *path, uint8_t hop_count)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    this->print_and_log("path = %s:", path);

    uint8_t *tx_buffer = this->frame_dlms_parameter_config_cmd(path, hop_count);

    if (!tx_buffer)
    {
        this->print_and_log("%s: frame command failed\n", __FUNCTION__);
        return FAILURE;
    }

    int tx_length = tx_buffer[1] + 1; // length field + 1 (start byte)

    int ret = this->transmit_command_and_validate_response(
        tx_buffer, tx_length, RETRY_COUNT_4);

    delete[] tx_buffer;

    if (ret == SUCCESS)
    {
        this->print_and_log("%s: DLMS parameter config pulled successfully\n",
                            __FUNCTION__);
        insert_update_dlms_parameter_config(this->target_mac_address,
                                            this->dlms_parameter_config_data, this->gateway_id);
        this->dlms_parameter_config_data = 0;
    }
    else
    {
        this->print_and_log("%s: failed to pull DLMS parameter config\n",
                            __FUNCTION__);
    }

    return ret;
}
uint8_t *Client::frame_dlms_parameter_config_cmd(uint8_t *path, uint8_t hop_count)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    // Validate total packet size
    size_t data_needed = hop_count * 4 + 2; // path + read_cmd + cmd_type
    if (data_needed > 128)
    {
        this->print_and_log("ERROR: Data too large: %zu > 128\n", data_needed);
        return nullptr;
    }

    size_t dest_ascii_len = (hop_count == 0) ? 4 * 2 : hop_count * 4 * 2;

    std::string safe_dest((const char *)path, dest_ascii_len);
    this->print_and_log("%s [PATH]=%s [HOP_COUNT]=%d\n",
                        __FUNCTION__, safe_dest.c_str(), hop_count);

    // ── Build on stack using same PMESHQuerycmd structure ────────────────
    PMESHQuerycmd query_cmd{}; // zero-initialised

    query_cmd.start_byte = HES_OTA_CMD_START_BYTE; // 0x2A
    query_cmd.cmd_type = MESH_COMMISSION_PACKET;   // 0x03

    // ── PAN ID — same as frame_NP_cmd_to_pull_data ──────────────────────
    std::array<char, 8> panid_bytes{};
    std::copy(this->PAN_ID, this->PAN_ID + 4, panid_bytes.begin() + 4);
    Utility::convert_asc_hex_string_to_bytes(query_cmd.panid,
                                             (uint8_t *)panid_bytes.data(), 16);

    // ── Source ID — same as frame_NP_cmd_to_pull_data ───────────────────
    Utility::convert_asc_hex_string_to_bytes(query_cmd.src_addr,
                                             (uint8_t *)this->Source_ID, 16);

    query_cmd.router_index = 0x00;       // router index: start at 0
    query_cmd.no_of_routers = hop_count; // total routers in mesh path

    // ── Path entries — convert ASCII hex path to binary ─────────────────

    Utility::convert_asc_hex_string_to_bytes(query_cmd.data, path,
                                             (hop_count == 0) ? 4 : hop_count * 4);

    // ── Append DLMS parameter config command after path ──────────────────
    // Two trailing bytes: read command (0x00) + command type (0xAC)
    uint8_t dlms_param_cmd[2] = {0x00, 0xAC};
    memcpy(query_cmd.data + ((hop_count == 0) ? 4 : hop_count * 4), dlms_param_cmd, sizeof(dlms_param_cmd));

    // ── Set total packet length ──────────────────────────────────────────
    // PMESH_HOPCNT_INDX covers: cmd_type + panid + src_addr + router_idx + no_of_routers
    query_cmd.length = PMESH_HOPCNT_INDX + ((hop_count == 0) ? 4 : hop_count * 4) + sizeof(dlms_param_cmd);

    // ── Copy to heap for return (stack destroyed on return) ──────────────
    uint8_t *pkt = new uint8_t[sizeof(PMESHQuerycmd)]();
    if (!pkt)
    {
        this->print_and_log("%s: allocation failed\n", __FUNCTION__);
        return nullptr;
    }

    memcpy(pkt, &query_cmd, sizeof(PMESHQuerycmd));

    this->print_and_log("%s: packet length=%d hop_count=%d\n",
                        __FUNCTION__, query_cmd.length, hop_count);
    return pkt;
}

uint8_t *Client::frame_NP_cmd_to_pull_data(uint8_t *destination,
                                           uint8_t hop_count)
{
    // `destination` is an ASCII-hex buffer (NOT guaranteed NUL-terminated). Build
    // a temporary std::string from the exact ASCII length and print that instead
    size_t dest_ascii_len =
        (hop_count ? (hop_count * 4) : 4) * 2; // 2 chars per byte
    std::string safe_dest((const char *)destination, dest_ascii_len);
    this->print_and_log(
        "frame_NP_cmd_to_pull_data [DES_ADD] =%s , [HOP_COUNT] =%d\n",
        safe_dest.c_str(), hop_count);
    // Validate total packet size: hop path + DLMS command
    size_t data_needed = hop_count * 4 + DLMS_CMD_LEN;
    if (data_needed > 128)
    {
        this->print_and_log("ERROR: Data too large: %zu > 128\n", data_needed);
        return nullptr; // Reject oversized packets
    }

    // BUILD on STACK (safe construction) - Local variables for packet assembly
    PMESHQuerycmd query_cmd{}; // Zero-initialized PMESH command structure
    DLMSQuerycmd dlms_cmd{};   // Zero-initialized DLMS NamePlate command

    // All your existing code (unchanged):
    query_cmd.start_byte = HES_OTA_CMD_START_BYTE; // PMESH packet start byte
    query_cmd.cmd_type = MESH_DATA_QUERY;          // Command type: Mesh data query

    // Convert PAN_ID (ASCII hex) → binary for PMESH header
    std::array<char, 8> panid_bytes{};

    std::copy(this->PAN_ID, this->PAN_ID + 4, panid_bytes.begin() + 4);

    Utility::convert_asc_hex_string_to_bytes(query_cmd.panid,
                                             (uint8_t *)panid_bytes.data(), 16);

    // Convert Source_ID (ASCII hex) → binary source address
    Utility::convert_asc_hex_string_to_bytes(query_cmd.src_addr,
                                             (uint8_t *)this->Source_ID, 16);

    query_cmd.router_index = 0x00;       // Current router index (start at 0)
    query_cmd.no_of_routers = hop_count; // Total routers in mesh path

    this->print_and_log("before conversion\n");

    // Copy destination path (mesh routing): hop_count * 4 bytes (MAC addresses)
    if (hop_count > 0)
    {
        Utility::convert_asc_hex_string_to_bytes(query_cmd.data, destination,
                                                 hop_count * 4);
    }
    else
    {
        Utility::convert_asc_hex_string_to_bytes(query_cmd.data, destination, 4);
    }

    this->print_and_log("after conversion\n");

    // Construct DLMS NamePlate query command (fixed structure)
    dlms_cmd.start_byte = DLMS_START_BYTE; // DLMS start byte
    dlms_cmd.length = 0x07;                // DLMS command length (7 bytes)
    dlms_cmd.page_index = 0x00;            // Page index (first page)
    dlms_cmd.frame_id = FI_INSTANT_DATA;   // Frame ID: Instantaneous/NamePlate data
    dlms_cmd.cmd_id = 0x00;                // Command ID (NamePlate pull)
    dlms_cmd.sub_cmd_id = 0x00;            // Sub-command ID
    dlms_cmd.data_index = 0x00;            // Data index

    // Calculate DLMS CRC (sum of all DLMS fields)
    dlms_cmd.crc = dlms_cmd.start_byte + dlms_cmd.length + dlms_cmd.page_index +
                   dlms_cmd.frame_id + dlms_cmd.cmd_id + dlms_cmd.sub_cmd_id +
                   dlms_cmd.data_index;

    if (hop_count > 0)
    {
        // Append DLMS command after mesh path in PMESH data field
        memcpy(query_cmd.data + (hop_count * 4), &dlms_cmd, sizeof(DLMSQuerycmd));
        // Set total PMESH packet length: header + path + DLMS
        query_cmd.length = PMESH_HOPCNT_INDX + (hop_count * 4) + DLMS_CMD_LEN;
    }
    else
    {
        memcpy(query_cmd.data + 4, &dlms_cmd, sizeof(DLMSQuerycmd));
        query_cmd.length = PMESH_HOPCNT_INDX + 4 + DLMS_CMD_LEN;
    }

    // 🔥 CRITICAL: COPY TO HEAP for RETURN - Stack vars destroyed on return
    uint8_t *pkt = new uint8_t[sizeof(PMESHQuerycmd)];
    if (!pkt)
        return nullptr; // Allocation failure

    memcpy(pkt, &query_cmd,
           sizeof(PMESHQuerycmd)); // Copy complete packet to heap

    return pkt; // HEAP - survives function return (caller must delete[])
}

/**
 * @brief Transmits PMESH/DLMS command and validates multi-stage response with
 * retries
 *
 * Implements state machine for OTA firmware update sequence:
 * 9B → 9D → 02 → 01 (Exit)
 * Handles page fragmentation, alternate paths, DLMS reconnection, timeouts.
 *
 * @param buf PMESHQuerycmd packet buffer (modified in-place for state
 * transitions)
 * @param length Initial packet length
 * @param maxRetries Maximum retry attempts before failure
 * @return SUCCESS/e_success_1 on completion, FAILURE on timeout/errors
 */
int Client::transmit_command_and_validate_response(uint8_t *buf, size_t length,
                                                   uint32_t maxRetries)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    ssize_t rxLen = 0;                   // Received data length (-1 = error)
    uint32_t retry = 0;                  // Current retry counter
    uint32_t retry_timeout = 0;          // Timeout-specific retry counter
    bool need_to_write = true;           // Flag to trigger next transmission
    bool got_any_response = false;       // Track if ANY response received
    bool need_to_write_dlms_pkt = false; // Flag for DLMS reconnection packets
    uint8_t buffer[512] = {0};           // Receive buffer for responses
    uint8_t dlms_query_buf[128] = {0};   // DLMS reconnection packet buffer
    size_t dlms_pkt_length = 0;          // Length of constructed DLMS packet
    int tried_alternate_path = 0;        // Alternate path attempt counter
    int ret = FAILURE;                   // Response processing return code
    int res = FAILURE;
    uint8_t tx_buffer[512] = {0};
    this->page_index_count = 0; // reset page index for next tx

    uint8_t hop_count = 0; // Number of mesh hops

    PMESHQuerycmd *Pmeshbuf =
        reinterpret_cast<PMESHQuerycmd *>(buf); // Cast buffer to PMESH structure
    hop_count = Pmeshbuf->no_of_routers;
    uint8_t offset =
        (hop_count ? hop_count * 4
                   : 4); // Extract offset for destination address using hop count
    std::queue<path_data_record> temp_queue =
        MySqlDatabase::hesATPathQueue; // Copy path queue

    // Main retry loop with state machine

    while (retry <= maxRetries)
    {
        // Check if gateway has disconnected
        if (this->gatewayStatus == Status::DISCONNECTED)
        {
            this->print_and_log("[transmit_command_and_validate_response] Gateway disconnected, terminating loop\n");
            return FAILURE;
        }
        if (ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("[transmit_command_and_validate_response(vector)] ODM_Flag or FUOTA_flag or Meter_Fuota_flag set at retry %u, terminating loop\n", retry);
            return FAILURE;
        }

        if (need_to_write) // Time to transmit next command?
        {
            if (!need_to_write_dlms_pkt) // Send original PMESH packet?
            {
                memcpy(tx_buffer, buf, length);

                tx_page_index = Pmeshbuf->data[offset + 2];
                set_recv_timeout_for_client(DLMS_PROFILE_TIMEOUT); // Set receive timeout for response
                this->poll_timeout = DLMS_PROFILE_TIMEOUT;
                if (this->write_to_client(buf, length) !=
                    SUCCESS) // Transmit PMESH packet
                {
                    this->print_and_log("Write to client failed\n");
                    break; // Exit on transmit failure
                }
                else
                {
                    this->print_and_log("Write to client success\n");
                }
            }
            else // Send DLMS reconnection packet
            {
                memcpy(tx_buffer, dlms_query_buf, dlms_pkt_length);

                if (this->write_to_client(dlms_query_buf, dlms_pkt_length) !=
                    SUCCESS) // Transmit DLMS packet
                {
                    this->print_and_log("Write to client failed\n");
                    break; // Exit on transmit failure
                }
                else
                {
                    this->print_and_log("Write to client success\n");
                }
            }
            need_to_write = false; // Transmission complete, await response
        }

        memset(buffer, 0, sizeof(buffer)); // Clear receive buffer
        rxLen = this->receive_data1(
            buffer, sizeof(buffer), this->endtime); // Blocking receive with timeout (-1 = error)

        if (rxLen > 0) // Valid response received
        {
            got_any_response = true; // Mark communication alive

            res = this->validate_response_buffer(tx_buffer, buffer);
            ret = FAILURE;
            if (res == SUCCESS)
            {
                ret = this->client_received_data(buffer,
                                                 rxLen); // Parse and validate response
            }
            else
            {
                ret = res;
            }

            switch (ret)
            {
            case SUCCESS:
            {
                if (buffer[2] == MESH_COMMISSION_PACKET_RESPONSE &&
                    buffer[15] == 0x9B && buffer[17] == 0x01 &&
                    buffer[16] == 0x00) // Stage 1: 9B ACK
                {
                    Pmeshbuf->data[offset] = 0x03;           // Prepare next stage
                    Pmeshbuf->data[offset + 1] = 0x9B;       // Next: 9B command
                    Pmeshbuf->data[offset + 2] = 0x00;       // Next: 9B
                    length = PMESH_HOPCNT_INDX + offset + 4; // Update length
                    Pmeshbuf->length = length - 1;           // Update length
                    need_to_write = true;                    // Trigger next transmit
                    retry = 0;                               // Reset retry counters
                    retry_timeout = 0;
                    got_any_response = false;
                    this->print_and_log("Send 9B command\n");
                }
                else // All pages complete
                {
                    this->print_and_log("No Remaining pkt\n");
                    this->page_index_count = 0; // Reset page counter
                    return ret;                 // success, stop retries
                }
            }
            break;
            case DLMS_ERROR:
            {
                if (buffer[rxLen - 2] == 0x04 && buffer[rxLen - 3] == 0x01)
                {
                    if (!handle_dlms_error_260(buf, length))
                    {
                        this->print_and_log("DLMS error 260 handling failed\n");
                        return FAILURE;
                    }
                    retry++;
                    need_to_write = true;
                    continue; // retry after handling DLMS error 260
                }
                this->print_and_log("[DLMS_ERROR]\n");
                return FAILURE;
            }
            case DLMS_CHECKSUM_ERROR:
            {
                this->print_and_log("[DLMS_CHECKSUM_ERROR]\n");
            }
            break;
            case SUCCES_NEXT_PAGE:
            {

                // frame the command again and send
                buf[PMESH_HOPCNT_INDX + (offset + 3)] =
                    ++this->page_index_count; // Increment page index
                this->print_and_log(
                    "More data pending, sending request for next page: %u\n",
                    this->page_index_count);
                buf[PMESH_HOPCNT_INDX + (offset + 8)] =
                    buf[PMESH_HOPCNT_INDX + (offset + 8)] + 1; // Increment CRC
                retry = 0;                                     // Reset retry counters
                retry_timeout = 0;
                need_to_write = true;
            }
            break;
            case DLMS_CONNECTION_FAILED: // DLMS layer connection lost
            {
                uint8_t offset = PMESH_HOPCNT_INDX + 1 +
                                 (hop_count ? hop_count * 4 : 4); // DLMS command offset
                memcpy(dlms_query_buf, buf, offset);              // Copy PMESH header + path
                dlms_query_buf[offset] = 0x2B;                    // DLMS reconnection command
                dlms_query_buf[offset + 5] = 0x02;                // Sub-command
                dlms_query_buf[offset + 6] = 0x01;                // Parameter
                dlms_pkt_length = offset + 8;                     // Set new packet length
                dlms_query_buf[offset + 1] = 0x07;                // Length field
                dlms_query_buf[offset + 7] =
                    dlms_query_buf[offset] + dlms_query_buf[offset + 5] +
                    dlms_query_buf[offset + 6] +
                    dlms_query_buf[offset + 1]; // Recalculate CRC

                if (buffer[24] != 0x01 && buffer[24] != 0x03)
                {
                    this->print_and_log("Retry count in dlms success %u for [%s] \n",
                                        retry, this->gateway_id);
                    retry = 0;
                    retry_timeout = 0; // Reset retry counters
                }
                else
                {
                    this->print_and_log("Retry count in dlms failure %u for [%s] \n",
                                        retry, this->gateway_id);
                    retry++; // Increment retry counter
                }
                need_to_write_dlms_pkt = true; // Switch to DLMS reconnection mode
                need_to_write = true;
            }
            break;
            case PAGE_INDEX_MISMATCH:
            {

                uint8_t offset = PMESH_HOPCNT_INDX + 1 + (hop_count ? hop_count * 4 : 4); // DLMS command offset
                this->Pmesh_header.assign(buf, buf + offset);

                handle_page_index_mismatch(0);

                retry++; // Increment retry counter
                need_to_write = true;
                continue; // Retry immediately with corrected page index
            }
            break;
            case DLMS_SUCCESS:
            {
                need_to_write_dlms_pkt = false;
                need_to_write = true;
            }
            break;
            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS: // Temporary conditions
            {
                this->need_to_validate_src_addr = true;
                // need to wait
                this->print_and_log("wait for response\n"); // Continue loop (implicit
                                                            // wait via receive timeout)
            }
            break;

            case PMESH_TIMEOUT_ERROR: // Mesh layer timeout - try alternate path
            {
                if (retry_timeout >= 2 && tried_alternate_path < 2 &&
                    buf[2] == MESH_DATA_QUERY) // Alternate path conditions met
                {
                    if (hop_count == 0)
                    {
                        this->print_and_log("NO ALTERNATE PATH TRY FOR GW\n");
                        return FAILURE;
                    }
                    bool alt_path_found = false; // Alternate path search result
                    uint8_t DlmsBuf[9] = {0};    // DLMS command backup

                    // ✅ BACKUP DLMS COMMAND - Calculate EXACT offset
                    size_t original_path_bytes = hop_count * 4;
                    size_t dlms_start_offset =
                        PMESH_HOPCNT_INDX + original_path_bytes + 1;
                    memcpy(DlmsBuf, &buf[dlms_start_offset], 8); // Exact DLMS location

                    this->print_and_log("DLMS Packet : ");
                    this->print_data_in_hex(DlmsBuf, 8); // Debug DLMS command

                    while (!temp_queue.empty()) // Search alternate paths
                    {
                        auto &alt_record = temp_queue.front(); // Current path candidate

                        this->print_and_log(
                            "Compare router_mac_address %.*s with target_mac_address %s\n",
                            alt_record.router_mac_address.size(),
                            alt_record.router_mac_address.data(), this->target_mac_address);

                        if (memcmp(this->target_mac_address,
                                   alt_record.router_mac_address.data(),
                                   16) == 0) // Path match found
                        {
                            this->print_and_log("Copying Alternate Path to TX Command\n");

                            alt_path_found = true; // Mark success

                            std::vector<uint8_t> alternate_path; // New path buffer

                            //  Copy ONLY path data (exclude null terminator)
                            size_t new_path_bytes = alt_record.hop_count * 4;

                            hop_count = alt_record.hop_count;

                            // Resize vector to hold the converted bytes
                            alternate_path.resize(new_path_bytes);

                            Utility::convert_asc_hex_string_to_bytes(
                                alternate_path.data(), alt_record.path_record.data(),
                                new_path_bytes); // Exact length!

                            this->print_and_log("Alternate path:");

                            this->print_data_in_hex(alternate_path.data(), new_path_bytes);

                            this->print_and_log("DLMSbuf:");

                            this->print_data_in_hex(DlmsBuf, 8);
                            //  CRITICAL: Calculate EXACT positions
                            size_t path_start = PMESH_HOPCNT_INDX + 1;
                            size_t new_dlms_start =
                                path_start +
                                new_path_bytes; // DLMS starts right after path ends

                            if (new_dlms_start + 8 > sizeof(PMESHQuerycmd))
                            {
                                this->print_and_log("Alternate path too large, skipping\n");
                                temp_queue.pop();
                                continue;
                            }

                            // Replace path
                            memcpy(&buf[path_start], alternate_path.data(), new_path_bytes);
                            buf[PMESH_HOPCNT_INDX] = alt_record.hop_count; // Update hop count

                            //  Restore DLMS at EXACT new position
                            memcpy(&buf[new_dlms_start], DlmsBuf, 8);

                            //  Recalculate TOTAL length
                            length = new_dlms_start +
                                     8;          // path_start + path_bytes + dlms(8) + length_field
                            buf[1] = length - 1; // Update PMESH length field

                            this->print_and_log("New packet length: %zu :", length);
                            this->print_data_in_hex(&buf[path_start], new_path_bytes + 8);

                            tried_alternate_path++;
                            retry = 0;
                            offset = alt_record.hop_count * 4; // Extract offset for destination address using hop count

                            retry_timeout = 0;
                            temp_queue.pop();
                            break;
                        }
                        temp_queue.pop(); // Pop element from temporary queue only
                    }
                    if (!alt_path_found)
                    {
                        this->print_and_log("Alternate Path Not found for %s\n",
                                            this->target_mac_address);
                        return FAILURE; // No alternate path available
                    }
                    else
                    {
                        this->print_and_log("Using Alternate Path, Retry count [%d]\n",
                                            retry);
                        ret = 0;
                        need_to_write = true;   // Retransmit next iteration
                        alt_path_found = false; // Reset for next timeout
                        continue;
                    }
                }
                else
                {
                    this->print_and_log("Retry %u: Time Out Data Received [%s]\n", retry,
                                        this->gateway_id);
                }
                if (tried_alternate_path > 2)
                {
                    this->print_and_log("TRIED ALTERNATE PATH %d, TIMEOUT RESPONSE\n",
                                        tried_alternate_path);
                    return FAILURE;
                }
                if (retry > 2)
                {
                    this->print_and_log(
                        "Retry %u: Time Out Data Received after 3 tries [%s]\n", retry,
                        this->gateway_id);
                    return FAILURE;
                }
            }
            break;
            case FAILED_RESPONSE:
                this->print_and_log("❌ FAILED RESPONSE");
                break;
            case FAILURE:
            default:
            {
                this->print_and_log("Retry %u: Unexpected Data Received [%s]\n", retry,
                                    this->gateway_id);
                break;
            }
            }
        }
        else // No response (timeout)
        {
            if (this->gatewayStatus == Status::DISCONNECTED ||
                this->duplicate_gateway == true)
            {
                this->print_and_log("Gateway_disconnected\n");
                break; // thread shutting down or duplicate connection
            }
            this->print_and_log("[⏰ POLL TIMEOUT]: %u for [%s]\n", retry,
                                this->gateway_id);
            need_to_write = true; // Retransmit next iteration
            retry++;              // Increment retry counter
        }
        if (ret == PMESH_TIMEOUT_ERROR ||
            ret == FAILED_RESPONSE) // Normal retry conditions
        {
            ret = 0;
            this->print_and_log("Retrying... %u for [%s]\n", retry, this->gateway_id);
            need_to_write = true; // resend on next iteration
            retry++;              // Increment retry counter
            retry_timeout++;      // Increment timeout counter
        }
        if ((retry > 2 || retry_timeout > 2)) // Max retries exceeded
        {
            this->print_and_log("POLL TIMEOUT retry %d, retry_timeout %d for [%s]\n",
                                retry, retry_timeout, this->gateway_id);
            break;
        }
    }

    if (maxRetries > 0 && !got_any_response) // Final cleanup: No communication
    {
        this->gatewayStatus = Status::DISCONNECTED;
        this->print_and_log("Disconnecting: [%s] after %u retries\n",
                            this->gateway_id, retry);
        this->print_and_log("Gateway status: %d\n", this->gatewayStatus);
        this->need_to_validate_src_addr =
            false; // Disable source address validation
    }

    return FAILURE; // Default failure (success paths return early)
}

/**
 * @brief Frames Scalar Profile command packet for pulling specific meter
 * profile data
 *
 * Constructs PMESH + DLMS command for Instantaneous/Billing/Daily/Block Load
 * profiles. Supports profile selection via parameter (1=IP, 2=BH, 3=DLP,
 * 4=BLP). Caller MUST delete[] returned pointer to avoid memory leak.
 *
 * @param path_record Pointer to hex-encoded mesh path (hop_count * 4 bytes)
 * @param hop_count Number of mesh routers in path (1-32 max)
 * @param profile Profile type: 1=Instantaneous, 2=Billing, 3=Daily Load,
 * 4=Block Load
 * @return Allocated PMESHQuerycmd packet or nullptr on error
 * @note Memory allocated with new[] - caller responsible for delete[]
 */
uint8_t *Client::frame_Scalar_Profile_cmd_to_pull(uint8_t *path_record,
                                                  uint8_t hop_count,
                                                  uint8_t profile)
{
    this->print_and_log(
        "Frame scalar profile\n"); // Debug: Profile pull initiated

    // SAFE: Bounds check - Validate total packet size
    size_t data_needed =
        hop_count * 4 + DLMS_CMD_LEN; // Mesh path + DLMS command size
    if (data_needed > 128)
    {
        this->print_and_log("ERROR: Data too large: %zu > 128\n", data_needed);
        return nullptr; // Reject oversized packets
    }

    // STACK - NO LEAKS, NO CRASHES! - Local variables for safe packet
    // construction
    PMESHQuerycmd query_cmd{}; // Zero-init ALL fields → No warnings!
    DLMSQuerycmd dlms_cmd{};   // Zero-init ALL fields → No warnings!

    // PMESH Header construction
    query_cmd.start_byte = HES_OTA_CMD_START_BYTE; // PMESH packet start byte
    query_cmd.cmd_type = MESH_DATA_QUERY;          // Command type: Mesh data query

    // Convert PAN_ID (ASCII hex, 4 chars) → binary PAN ID (8 bytes)
    std::array<char, 8> panid_bytes{};
    std::copy(this->PAN_ID, this->PAN_ID + 4, panid_bytes.begin() + 4);
    Utility::convert_asc_hex_string_to_bytes(query_cmd.panid,
                                             (uint8_t *)panid_bytes.data(), 16);

    // Convert Source_ID (ASCII hex) → binary source address (8 bytes)
    Utility::convert_asc_hex_string_to_bytes(query_cmd.src_addr,
                                             (uint8_t *)this->Source_ID, 16);

    // Mesh routing fields
    query_cmd.router_index = 0x00;       // Current router index (start at 0)
    query_cmd.no_of_routers = hop_count; // Total routers in mesh path

    // Copy mesh path: hop_count * 4 bytes (MAC addresses in hex → binary)
    if (hop_count > 0)
    {
        Utility::convert_asc_hex_string_to_bytes(query_cmd.data, path_record,
                                                 hop_count * 4);
    }
    else
    {
        Utility::convert_asc_hex_string_to_bytes(query_cmd.data, path_record, 4);
    }

    // Profile-specific DLMS command construction
    dlms_cmd.start_byte = DLMS_START_BYTE; // DLMS start byte
    dlms_cmd.length = 0x07;                // Fixed DLMS command length (7 bytes)
    dlms_cmd.page_index = 0x00;            // First page (page_index=0)
    dlms_cmd.frame_id =
        FI_OBIS_CODES_SCALAR_LIST; // Frame ID: OBIS scalar list request

    // Profile type → DLMS command ID mapping
    switch (profile)
    {
    case 1: // Instantaneous Profile
        dlms_cmd.cmd_id = 0x01;
        break;
    case 2: // Billing History Profile
        dlms_cmd.cmd_id = 0x02;
        break;
    case 3: // Daily Load Profile
        dlms_cmd.cmd_id = 0x03;
        break;
    case 4: // Block Load Profile
        dlms_cmd.cmd_id = 0x04;
        break;
    default: // Invalid profile
        this->print_and_log("Unknown Command ID: %d\n", profile);
        return nullptr; // Reject unknown profile
    }

    // DLMS command completion fields
    dlms_cmd.sub_cmd_id = 0x00; // Sub-command ID (none)
    dlms_cmd.data_index = 0x00; // Data index (start)

    // Calculate DLMS CRC (sum of all 7 DLMS fields)
    dlms_cmd.crc = dlms_cmd.start_byte + dlms_cmd.length + dlms_cmd.page_index +
                   dlms_cmd.frame_id + dlms_cmd.cmd_id + dlms_cmd.sub_cmd_id +
                   dlms_cmd.data_index;

    if (hop_count > 0)
    {
        // Copy DLMS to path end - Append after mesh path data
        memcpy(query_cmd.data + (hop_count * 4), &dlms_cmd, sizeof(DLMSQuerycmd));
        // Set total PMESH packet length: header + path + DLMS
        query_cmd.length = PMESH_HOPCNT_INDX + (hop_count * 4) + DLMS_CMD_LEN;
    }
    else
    {
        // Copy DLMS to path end - Append after mesh path data
        memcpy(query_cmd.data + 4, &dlms_cmd, sizeof(DLMSQuerycmd));
        // Set total PMESH packet length: header + path + DLMS
        query_cmd.length = PMESH_HOPCNT_INDX + 4 + DLMS_CMD_LEN;
    }

    // CRITICAL: Copy STACK → HEAP for return - Stack destroyed on function exit
    uint8_t *pkt = new uint8_t[sizeof(PMESHQuerycmd)]; // Heap allocation
    if (!pkt)
    {
        this->print_and_log("FATAL: Heap allocation failed\n");
        return nullptr; // Allocation failure
    }
    memcpy(pkt, &query_cmd,
           sizeof(PMESHQuerycmd)); // Copy complete packet to heap

    return pkt; // SAFE HEAP POINTER - caller must delete[]
}

int Client::pull_NP_at_init_con()
{
    this->print_and_log(
        "NAME_PLATE PULL\n"); // Log: NamePlate pull sequence started

    // PHASE 1: Send NamePlate pull commands for ALL meters
    std::queue<meter_data_record> temp_queue2 =
        MySqlDatabase::hesNPDataQueue; // Copy queue again (original unchanged)

    while (!temp_queue2.empty())
    {
        auto &router_mac_add =
            temp_queue2.front(); // Get front queue element (meter record)

        // Copy meter MAC address to global target (up to 16 bytes + null terminator)
        size_t mac_len = std::min<size_t>(router_mac_add.meter_mac_address.size(), 16);
        memcpy(this->target_mac_address,
               router_mac_add.meter_mac_address.data(), mac_len);
        if (mac_len < 16)
        {
            this->print_and_log("%s: unexpected MAC length %zu, expected 16\n",
                                __FUNCTION__, mac_len);
            memset(this->target_mac_address + mac_len, 0, 17 - mac_len);
        }
        this->target_mac_address[16] = '\0';

        // Make a NUL-terminated safe copy of the ASCII hex path prior to use.
        // size_t path_ascii_len = router_mac_add.path_record.size();

        size_t path_ascii_len =
            strnlen(reinterpret_cast<const char *>(
                        router_mac_add.path_record.data()),
                    router_mac_add.path_record.size());

        std::string safe_path((const char *)router_mac_add.path_record.data(),
                              path_ascii_len);

        // check for DLMS parameter in database and update the global variable
        if (!if_parameter_config(target_mac_address))
        {
            if (pull_parameter_config_for_a_meter((uint8_t *)safe_path.c_str(), router_mac_add.hop_count) == FAILURE)
            {
                temp_queue2.pop(); // Remove processed meter from temporary queue
                this->hesNPDataQueue.pop();
                continue;
            }
        }

        // fetch parameter config status

        this->dlms_parameter_config_data_available = this->fetch_parameter_config_status(target_mac_address);
        if (!this->dlms_parameter_config_data_available)
        {
            this->print_and_log("Failed to fetch parameter config status for meter: %s\n", target_mac_address);
            temp_queue2.pop(); // Remove processed meter from temporary queue
            this->hesNPDataQueue.pop();
            continue;
        }

        // Frame NamePlate pull command using pre-populated (NUL-terminated) path
        uint8_t *tx_buffer = this->frame_NP_cmd_to_pull_data(
            (uint8_t *)safe_path.c_str(), router_mac_add.hop_count);

        if (tx_buffer)
        {
            int tx_length =
                tx_buffer[1] + 1; // Extract packet length from PMESH length field

            // Transmit NamePlate command + validate response (max 4 retries)
            int ret = this->transmit_command_and_validate_response(
                tx_buffer, tx_length, RETRY_COUNT_4);

            // match allocation from frame_NP_cmd_to_pull_data (new[])
            delete[] tx_buffer; // Free heap-allocated transmit buffer

            // update to database
            if (ret == SUCCESS)
            {
                this->insert_name_plate_db((const char *)this->target_mac_address,
                                           (const char *)this->gateway_id,
                                           (const ODM_NamePlateProfile)this->name_plate,
                                           this->time_str);
                this->name_plate = ODM_NamePlateProfile{};
                this->dlms_parameter_config_data_available = 0;
            }
            else
            {
                this->print_and_log("Gateway status1:%d\n", this->gatewayStatus);
                if (this->gatewayStatus == DISCONNECTED)
                {
                    this->print_and_log("Gateway Disconnected during NamePlate pull\n");
                    return FAILURE;
                }
                this->print_and_log("transmit_command_and_validate_response Failed\n");
            }

            temp_queue2.pop(); // Remove processed meter from temporary queue
            this->hesNPDataQueue.pop();
        }
    }
    return SUCCESS; // All NamePlate pulls completed
}

int Client::pull_scalar_profile()
{
    this->print_and_log("Scalar Pull\n"); // Log: Scalar profile pull started

    std::queue<meter_details> temp_queue2 =
        MySqlDatabase::meterDetailsQueue; // Copy NamePlate queue

    // Process all meters in queue
    while (!temp_queue2.empty())
    {
        meter_details &router_mac_add =
            temp_queue2.front(); // Get front queue element

        // Copy meter MAC address to target (16 bytes + null)
        memcpy(this->target_mac_address,
               (uint8_t *)router_mac_add.meter_mac_address.data(), 16);
        this->target_mac_address[16] = '\0';

        // Copy manufacturer name (variable length) into dynamic string
        this->meter_manufacture_name.assign(
            reinterpret_cast<const char *>(
                router_mac_add.meter_manufacture_name.data()),
            router_mac_add.meter_manufacture_name.size());

        // Keep firmware as fixed-size C string for now
        this->meter_fw_version.assign(
            reinterpret_cast<const char *>(router_mac_add.meter_fw_version.data()),
            router_mac_add.meter_fw_version.size());

        // Set meter phase from queue data
        this->meter_phase = router_mac_add.meter_phase;

        // Frame scalar profile command (1=IP, 2=BH, 3=DLP, 4=BLP)
        // Ensure path is NUL-terminated by making a local copy from the stored
        // ASCII length
        size_t scalar_path_ascii_len = router_mac_add.path_record.size();
        std::string scalar_safe_path(
            (const char *)router_mac_add.path_record.data(), scalar_path_ascii_len);

        uint8_t *tx_buffer = this->frame_Scalar_Profile_cmd_to_pull(
            (uint8_t *)scalar_safe_path.c_str(), router_mac_add.hop_count,
            router_mac_add.profile_id);

        if (tx_buffer)
        {
            int tx_length =
                tx_buffer[1] + 1; // Extract packet length from length field

            // Transmit and validate response (max 4 retries)
            int ret = this->transmit_command_and_validate_response(
                tx_buffer, tx_length, RETRY_COUNT_4);

            delete[] tx_buffer; // Free heap-allocated packet

            if (ret == SUCCESS) // Transmit/validation failed
            {
                this->print_and_log("Transmit or validation SUCCESS\n");
            }
            else
            {
                this->print_and_log("Gateway status1: %d\n", this->gatewayStatus);
                if (this->gatewayStatus == DISCONNECTED)
                {
                    this->print_and_log(
                        "Gateway Disconnected during Scalar Profile pull\n");
                    return FAILURE;
                }
                this->print_and_log("TX Failed [%s]\n", this->gateway_id);
            }
        }
        else
        {
            this->print_and_log("Failed to frame a command for node: %s\n",
                                router_mac_add.meter_mac_address.data());
        }
        temp_queue2.pop();
        this->meterDetailsQueue.pop(); // Remove processed meter from queue
    }
    if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
        FUOTA_flag == 1 || Meter_Fuota_flag == 1)
    {
        this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
        return FAILURE;
    }
    return SUCCESS; // All meters processed
}

bool Client::unsilence_network()
{
    std::queue<silenceND> temp_queue = MySqlDatabase::silencedNDQueue;
    silenceND node_list[100];
    int node_count = 0;

    // Copy queue → array (unchanged)
    while (!temp_queue.empty())
    {
        node_list[node_count] = temp_queue.front();
        node_count++;
        temp_queue.pop();
    }

    if (node_count == 0)
    {
        this->print_and_log("No nodes in queue\n");
        return SUCCESS;
    }

    uint8_t max_hop = 0;
    for (int i = 0; i < node_count; i++)
    {
        if (node_list[i].hop_count > max_hop)
            max_hop = node_list[i].hop_count;
    }

    int total_processed = 0;
    for (int current_hop = max_hop; current_hop >= 0; current_hop--)
    {
        this->print_and_log("\n--- Processing hop_count = %d ---\n", current_hop);

        for (int i = 0; i < node_count; i++)
        {
            if (node_list[i].hop_count == current_hop)
            {
                silenceND &node = node_list[i];

                // ✅ TEMP STRINGS with NULL TERMINATOR (LOCAL!)
                size_t path_len = std::min(node.path_record.size(), size_t(64));

                std::string safe_path((const char *)node.path_record.data(), path_len);
                std::string safe_mac((const char *)node.meter_mac_address.data(), 16);

                // ✅ PASS c_str() to functions
                uint8_t *tx_buffer = this->frame_unsilence_cmd(
                    (uint8_t *)safe_path.c_str(), node.hop_count);

                int ret = FAILURE;
                if (tx_buffer)
                {
                    int tx_length = tx_buffer[1] + 1;
                    ret = this->transmit_command_and_validate_response(
                        tx_buffer, tx_length, RETRY_COUNT_4);
                    delete[] tx_buffer;

                    if (ret == SUCCESS)
                    {
                        // ✅ SAFE PRINTING
                        this->print_and_log("✅ SUCCESS hop=%d path=%s mac=%s\n",
                                            current_hop, safe_path.c_str(),
                                            safe_mac.c_str());

                        // ✅ SAFE DB DELETE
                        if (this->delete_node_from_db((uint8_t *)safe_mac.c_str(),
                                                      this->gateway_id) == FAILURE)
                        {
                            this->print_and_log("❌ DB delete failed\n");
                        }

                        node.hop_count = max_hop + 1; // Mark processed
                        total_processed++;
                    }
                    else
                    {
                        this->print_and_log("Gateway status: %d\n", this->gatewayStatus);
                        if (this->gatewayStatus == DISCONNECTED)
                        {
                            return FAILURE;
                        }
                    }
                }
            }
        }
    }

    this->print_and_log("✅ COMPLETE: %d/%d nodes\n", total_processed,
                        node_count);
    return SUCCESS;
}

uint8_t *Client::frame_unsilence_cmd(uint8_t *path_record, uint8_t hop_count)
{
    // Ternary offset: hop_count ? hop_count * 4 : 4 + DLMS_CMD_LEN
    size_t data_needed = (hop_count ? hop_count * 4 : 4) + DLMS_CMD_LEN;

    if (data_needed > 128)
    {
        this->print_and_log("ERROR: Data too large: %zu > 128\n", data_needed);
        return nullptr; // Reject oversized packets
    }

    // Allocate a contiguous byte buffer on the heap (caller will delete[])
    uint8_t *pkt = new uint8_t[sizeof(PMESHQuerycmd)];
    if (!pkt)
        return nullptr;

    PMESHQuerycmd *query_cmd = reinterpret_cast<PMESHQuerycmd *>(pkt);
    memset(query_cmd, 0, sizeof(PMESHQuerycmd));

    // PMESH Header construction
    query_cmd->start_byte = HES_OTA_CMD_START_BYTE; // PMESH start byte
    query_cmd->cmd_type = MESH_COMMISSION_PACKET;   // Commissioning packet type

    // Convert PAN_ID (ASCII hex) → binary PAN ID
    std::array<char, 8> panid_bytes{};
    std::copy(this->PAN_ID, this->PAN_ID + 4, panid_bytes.begin() + 4);
    Utility::convert_asc_hex_string_to_bytes(query_cmd->panid,
                                             (uint8_t *)panid_bytes.data(), 16);

    // Convert Source_ID → binary source address
    Utility::convert_asc_hex_string_to_bytes(query_cmd->src_addr,
                                             (uint8_t *)this->Source_ID, 16);

    // Mesh routing fields
    query_cmd->router_index = 0x00;       // Current router index
    query_cmd->no_of_routers = hop_count; // Total routers in path

    // Copy mesh path to data field
    // Copy mesh path to data field (ternary for hop_count=0)
    Utility::convert_asc_hex_string_to_bytes(query_cmd->data, path_record,
                                             (hop_count ? hop_count * 4 : 4));

    // Unsilence command (9B wake command) - build on stack
    UnsilenceQuerycmd unslinec_cmd{};
    unslinec_cmd.start_byte = 0x00;
    unslinec_cmd.cmd = 0x9B;
    // unslinec_cmd.write = 0x00; // read operation

    // Append unsilence command after mesh path
    uint8_t *unsilence_bytes = reinterpret_cast<uint8_t *>(&unslinec_cmd);
    memcpy(query_cmd->data + (hop_count ? (hop_count * 4) : 4), unsilence_bytes,
           sizeof(UnsilenceQuerycmd));

    // Set total packet length: header + path + unsilence command
    query_cmd->length =
        PMESH_HOPCNT_INDX + (hop_count ? (hop_count * 4) : 4) + UNSILECE_CMD_LEN;

    return pkt; // caller must delete[] this buffer
}

void Client::Insert_receive_data_offset()
{
    char query_buf[MAX_QUERY_BUFFER] = {0};
    // Safely extract latest instantaneous values (fall back to 0/empty if not
    // present)
    int32_t freq_val = 0;
    std::string meter_rtc_time = "";
    int8_t rssi_val = 0;
    int8_t noise_val = 0;
    int16_t temp = 0;
    uint32_t tdc = 0;

    if (!this->IP.data[IP_FREQUENCY_OFFSET].empty())
    {
        freq_val = this->IP.data[IP_FREQUENCY_OFFSET].back().int8Value;
        freq_val = (freq_val * 25000) / 64;
    }
    if (!this->IP.data[IP_RTC].empty())
        meter_rtc_time = this->IP.data[IP_RTC].back().getAsString();
    if (!this->IP.data[IP_RSSI].empty())
        rssi_val = static_cast<int>(this->IP.data[IP_RSSI].back().int8Value);
    if (!this->IP.data[IP_NOISE_FLOOR].empty())
        noise_val =
            static_cast<int>(this->IP.data[IP_NOISE_FLOOR].back().int8Value);
    if (!this->IP.data[IP_TDC_VALUE].empty())
    {
        uint32_t tdc_raw =
            static_cast<int>(this->IP.data[IP_TDC_VALUE].back().int8Value);
        uint8_t *bytes = reinterpret_cast<uint8_t *>(&tdc_raw);
        tdc = (static_cast<uint32_t>(bytes[0]) << 24) | // MSB
              (static_cast<uint32_t>(bytes[1]) << 16) |
              (static_cast<uint32_t>(bytes[2]) << 8) |
              (static_cast<uint32_t>(bytes[3])); // LSB
    }
    if (!this->IP.data[IP_TEMP].empty())
    {
        int16_t original_int16 = this->IP.data[IP_TEMP].back().int16Value;
        this->print_and_log("[ORIGINAL TEMP VALUE] = %d\n", original_int16);
        uint8_t *bytes = reinterpret_cast<uint8_t *>(&original_int16);

        // Reverse 2 bytes for int16_t: [b0,b1] → [b1,b0]
        temp = static_cast<int16_t>((bytes[0] << 8) | bytes[1]);
    }
    this->print_and_log("[FREQ_OFFSET] = %d || [RSSI] = %d || [NOISE] = %d || "
                        "[TEMP] = %d || [TDC] = %d\n",
                        freq_val, rssi_val, noise_val, temp, tdc);
    // Build query with correct format specifiers
    snprintf(query_buf, sizeof(query_buf),
             "INSERT INTO "
             "rf_param_info(gateway_id,meter_mac_address,meter_sl_no,frequency_"
             "offset,frequency_last_download_time,meter_rtc_time,rssi_value,"
             "noise_floor,temprature,tdc) "
             "VALUES('%s','%s','%s',%d,'%s','%s',%d,%d,%d,%d)",
             this->DB_parameter.gateway_id.c_str(),
             this->DB_parameter.meter_mac_address.c_str(),
             this->DB_parameter.meter_serial_no.c_str(), freq_val,
             this->DB_parameter.last_download_time.c_str(),
             meter_rtc_time.c_str(), rssi_val, noise_val, temp, tdc);

    int db_result = execute_query(query_buf); // 0=SUCCESS, non-zero=FAILURE

    if (db_result == 0)
    { // ✅ SUCCESS
        this->print_and_log(
            "[DB] 🗄️ INSERT RECEIVE DATA OFFSET ✅ | Offset=%d | Meter=%s\n",
            freq_val, this->DB_parameter.meter_serial_no.c_str());
    }
    else
    { // ✅ FAILURE
        this->print_and_log("[DB] 🗄️ INSERT RECEIVE DATA OFFSET ❌ | Meter=%s \n",
                            this->DB_parameter.meter_serial_no.c_str());
    }
}

void Client::Update_Insert_Ping_request(uint8_t download_type, uint8_t status)
{
    char query_buf[MAX_QUERY_BUFFER] = {0};
    int req_id = 0;
    this->pingnode_detail.Time_rx = std::chrono::steady_clock::now();
    this->pingnode_detail.time_duration =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            this->pingnode_detail.Time_rx - this->pingnode_detail.Time_tx)
            .count();
    if (download_type == PING_NODE)
    {
        if (this->pingnode_detail.ping_count == 0) // First ping request
        {
            snprintf(
                query_buf, sizeof(query_buf),
                "UPDATE dlms_on_demand_ping_request SET status = %d, "
                "last_download_time = '%s', time_duration = %llu WHERE gateway_id = "
                "'%s' AND target_mac_address = '%s' AND request_id = %zu",
                status, this->DB_parameter.last_download_time.c_str(),
                (unsigned long long)this->pingnode_detail.time_duration,
                this->DB_parameter.gateway_id.c_str(),
                this->DB_parameter.meter_mac_address.c_str(),
                this->DB_parameter.req_id);

            req_id = this->DB_parameter.req_id;
        }
        else
        {
            snprintf(query_buf, sizeof(query_buf),
                     "INSERT INTO dlms_on_demand_ping_request("
                     "gateway_id,gateway_type,meter_sno,download_sub_data_type,"
                     "target_mac_address,request_command,status,request_id,last_"
                     "download_time,time_duration) "
                     "VALUES('%s',%d,'%s',%d,'%s','%s',%d,%zu,'%s',%llu)",

                     // 6 VALUES :
                     this->pingnode_detail.gateway_id.c_str(),
                     this->pingnode_detail.gateway_type.back(),
                     this->pingnode_detail.meter_serial_no.c_str(), download_type,
                     this->pingnode_detail.target_mac_address.c_str(),
                     this->pingnode_detail.req_command.c_str(), status,
                     this->pingnode_detail.request_id.back(),
                     this->DB_parameter.last_download_time.c_str(),
                     (unsigned long long)this->pingnode_detail.time_duration);

            req_id = this->pingnode_detail.request_id.back();
        }
    }
    else
    {
        snprintf(query_buf, sizeof(query_buf),
                 "UPDATE dlms_on_demand_ping_request SET status = %d, "
                 "last_download_time = '%s', time_duration = %llu WHERE gateway_id "
                 "= '%s' AND target_mac_address = '%s' AND request_id = %zu",
                 status, this->DB_parameter.last_download_time.c_str(),
                 (unsigned long long)this->pingnode_detail.time_duration,
                 this->DB_parameter.gateway_id.c_str(),
                 this->DB_parameter.meter_mac_address.c_str(),
                 this->DB_parameter.req_id);

        req_id = this->DB_parameter.req_id;
    }
    int db_result = execute_query(query_buf);
    if (db_result == 0)
    { // ✅ SUCCESS
        this->print_and_log("[DB] 🗄️ INSERT ✅ | Type=%u | ReqID=%zu\n",
                            download_type, req_id);
        clear_profile_for_type(download_type);
    }
    else
    { // ✅ FAILURE
        this->print_and_log("[DB] 🗄️ INSERT ❌ | Type=%u \n", download_type);
    }
}

void Client::ping_node_details(const std::vector<std::string> &parts,
                               DBparameters &DB_parameter)
{
    this->print_and_log("Ping Node/Meter Details\n");
    this->pingnode_detail.gateway_id =
        parts.size() > 1 ? parts[1] : std::string();
    uint8_t hop_count = 0;
    if (parts.size() > 2 && !parts[2].empty())
        hop_count = static_cast<uint8_t>(std::stoi(parts[2]));
    if (hop_count == 0)
        this->pingnode_detail.gateway_type.push_back(1);
    else
        this->pingnode_detail.gateway_type.push_back(0);
    if (!parts.empty())
        this->pingnode_detail.request_id.push_back(
            static_cast<size_t>(std::stoul(parts[0])));
    this->pingnode_detail.meter_serial_no = DB_parameter.meter_serial_no;
    this->pingnode_detail.target_mac_address = DB_parameter.meter_mac_address;
    // Join parts into a single command string for DB storage
    std::string joined_cmd;
    for (size_t i = 0; i < parts.size(); ++i)
    {
        if (i)
            joined_cmd += ':';
        joined_cmd += parts[i];
    }
    this->pingnode_detail.req_command = joined_cmd;
    this->pingnode_detail.ping_count = 0;
}

int Client::validate_response_buffer(uint8_t *tx_buffer, uint8_t *rx_buffer)
{
    PMESHQuerycmd *tx_buf =
        reinterpret_cast<PMESHQuerycmd *>(const_cast<uint8_t *>(tx_buffer));
    OtaCmdResponse *rx_buf =
        reinterpret_cast<OtaCmdResponse *>(const_cast<uint8_t *>(rx_buffer));

    uint8_t hop_count = tx_buffer[12];
    // uint8_t rx_hop_count = rx_buffer[12];
    // If hop_count == 0 → gateway, else router
    const uint8_t base_offset =
        hop_count ? (hop_count * 4) : 4; // ternary as requested
    const uint8_t base_offset2 =
        hop_count ? PMESH_HOPCNT_INDX + (hop_count * 4)
                  : PMESH_HOPCNT_INDX + 4; // ternary as requested
    const uint8_t page_idx_tx = tx_buf->data[base_offset + 2];
    const uint8_t frame_id_tx = tx_buf->data[base_offset + 3];
    const uint8_t cmd_id_tx = tx_buf->data[base_offset + 4];
    const uint8_t sub_cmd_tx = tx_buf->data[base_offset + 5];

    if (tx_buf->cmd_type == PING_NODE)
    {
        if (rx_buf->packet_type == 0x0E)
        {
            this->print_and_log("PING NODE response received\n");
            return SUCCESS;
        }
        else
        {
            this->print_and_log("Invalid response type for PING NODE: 0x%02X\n",
                                rx_buf->packet_type);
            return INVALID_RESPONSE;
        }
    }
    if (rx_buf->packet_type == MESH_DATA_RESPONSE)
    {
        const uint8_t page_idx_rx = rx_buf->data[3];
        const uint8_t frame_id_rx = rx_buf->data[4];
        const uint8_t cmd_id_rx = rx_buf->data[5];
        const uint8_t sub_cmd_rx = rx_buf->data[6];

        if (rx_buf->data[3] == 0x00 && rx_buf->data[4] == 0x00 &&
            rx_buf->data[5] == 0x00 && rx_buf->data[6] == 0x02)
        {
            return SUCCESS;
        }
        if (rx_buf->data[0] == 0x2C)
            return SUCCESS;

        if (page_idx_tx != page_idx_rx)
        {
            this->print_and_log(
                "Invalid Page index ❌ | tx_buf = 0x%02X, rx_buf = 0x%02X\n",
                page_idx_tx, page_idx_rx);
            return PAGE_INDEX_MISMATCH;
        }
        if (frame_id_tx != frame_id_rx)
        {
            this->print_and_log(
                "Invalid Frame ID ❌ | tx_buf = 0x%02X, rx_buf = 0x%02X\n",
                frame_id_tx, frame_id_rx);
            return INVALID_RESPONSE;
        }
        if (cmd_id_tx != cmd_id_rx)
        {
            this->print_and_log(
                "Invalid Command ID ❌ | tx_buf = 0x%02X, rx_buf = 0x%02X\n",
                cmd_id_tx, cmd_id_rx);
            return INVALID_RESPONSE;
        }
        if (sub_cmd_tx != sub_cmd_rx)
        {
            this->print_and_log(
                "Invalid Sub Command ID ❌ | tx_buf = 0x%02X, rx_buf = 0x%02X\n",
                sub_cmd_tx, sub_cmd_rx);
            return INVALID_RESPONSE;
        }
    }
    else if (rx_buf->packet_type == MESH_COMMISSION_PACKET_RESPONSE)
    {
        const uint8_t cmd_tx = tx_buf->data[base_offset + 1];

        const uint8_t cmd_rx = rx_buffer[UNSILENCE_RESPONSE_LEN - 2];
        const uint8_t res = rx_buffer[UNSILENCE_RESPONSE_LEN - 1];
        if (cmd_rx != cmd_tx)
        {
            this->print_and_log(
                "Invalid Command type ❌ | tx_buf = 0x%02X, rx_buf = 0x%02X\n",
                cmd_tx, cmd_rx);
            return INVALID_RESPONSE;
        }
        if (res != 0x00)
        {
            this->print_and_log("Failed response❌\n");
            return FAILED_RESPONSE;
        }
        return SUCCESS;
    }
    else if (rx_buf->packet_type == MESH_DATA_QUERY)
    {
        const uint8_t page_idx_rx = rx_buffer[base_offset2 + 3];
        const uint8_t frame_id_rx = rx_buffer[base_offset2 + 4];
        const uint8_t cmd_id_rx = rx_buffer[base_offset2 + 5];

        if (page_idx_tx != page_idx_rx)
        {
            this->print_and_log(
                "Invalid Page index ❌ | tx_buf = 0x%02X, rx_buf = 0x%02X\n",
                page_idx_tx, page_idx_rx);
            return PAGE_INDEX_MISMATCH;
        }
        if (frame_id_tx != frame_id_rx)
        {
            this->print_and_log(
                "Invalid Frame ID ❌ | tx_buf = 0x%02X, rx_buf = 0x%02X\n",
                frame_id_tx, frame_id_rx);
            return INVALID_RESPONSE;
        }
        if (cmd_id_tx != cmd_id_rx)
        {
            this->print_and_log(
                "Invalid Command ID ❌ | tx_buf = 0x%02X, rx_buf = 0x%02X\n",
                cmd_id_tx, cmd_id_rx);
            return INVALID_RESPONSE;
        }
    }

    this->print_and_log("Valid Response Frame ✅\n");
    return SUCCESS;
}

void Client::validate_NP_for_db()
{
    // Ensure common DB parameters are initialized
    ensure_db_parameters();
    if (name_plate.data[NP_METER_SERIALNUMBER].empty())
    {
        this->print_and_log(
            "NP_METER_SERIALNUMBER data empty, assigning default empty string\n");
        DLMSValue val;
        val.setString("");
        name_plate.data[NP_METER_SERIALNUMBER].push_back(val);
    }
    if (name_plate.data[NP_DEVICE_ID].empty())
    {
        this->print_and_log(
            "NP_DEVICE_ID data empty, assigning default empty string\n");
        DLMSValue val;
        val.setString("");
        name_plate.data[NP_DEVICE_ID].push_back(val);
    }
    if (name_plate.data[NP_MANUFACTURE_NAME].empty())
    {
        this->print_and_log(
            "NP_MANUFACTURE_NAME data empty, assigning default empty string\n");
        DLMSValue val;
        val.setString("");
        name_plate.data[NP_MANUFACTURE_NAME].push_back(val);
    }
    if (name_plate.data[NP_METER_FIRMWARE].empty())
    {
        this->print_and_log(
            "NP_METER_FIRMWARE data empty, assigning default empty string\n");
        DLMSValue val;
        val.setString("");
        name_plate.data[NP_METER_FIRMWARE].push_back(val);
    }
    if (name_plate.data[NP_METER_PHASE].empty())
    {
        this->print_and_log("NP_METER_PHASE data empty, assigning default 0\n");
        DLMSValue val;
        val.setUint8(0);
        name_plate.data[NP_METER_PHASE].push_back(val);
    }
    if (name_plate.data[NP_CATEGORY].empty())
    {
        this->print_and_log(
            "NP_CATEGORY data empty, assigning default empty string\n");
        DLMSValue val;
        val.setString("");
        name_plate.data[NP_CATEGORY].push_back(val);
    }
    if (name_plate.data[NP_CURRENT_RATING].empty())
    {
        this->print_and_log(
            "NP_CURRENT_RATING data empty, assigning default empty string\n");
        DLMSValue val;
        val.setString("");
        name_plate.data[NP_CURRENT_RATING].push_back(val);
    }
    if (name_plate.data[NP_MANUFACTURE_YEAR].empty())
    {
        this->print_and_log(
            "NP_MANUFACTURE_YEAR data empty, assigning default 0\n");
        DLMSValue val;
        val.setUint16(0);
        name_plate.data[NP_MANUFACTURE_YEAR].push_back(val);
    }
    // DB parameter defaults handled by ensure_db_parameters()
}

void Client::validate_IP_for_db()
{
    // Ensure common DB parameters are initialized
    ensure_db_parameters();

    // Helper lambda to ensure DLMSValue vector has at least one valid entry with
    // debug
    auto ensure_dlms_value = [this](std::vector<DLMSValue> &data,
                                    DLMSDataType type, const char *param_name,
                                    float fval = 0.0f,
                                    std::vector<uint8_t> octet = {},
                                    bool bval = false)
    {
        if (data.empty() || data[0].type == DLMS_DATA_TYPE_NONE)
        {
            this->print_and_log("%s data empty or NONE, assigning default value\n",
                                param_name);

            DLMSValue val;
            switch (type)
            {
            case DLMS_DATA_TYPE_OCTET_STRING:
                val.setOctetString(octet);
                break;
            case DLMS_DATA_TYPE_FLOAT32:
                val.setFloat32(fval);
                break;
            case DLMS_DATA_TYPE_BOOLEAN:
                val.setBool(bval);
                break;
            default:
                val.setFloat32(0.0f);
                break;
            }
            data.push_back(val);
        }
    };

    // RTC (Octet String)
    ensure_dlms_value(IP.data[IP_RTC], DLMS_DATA_TYPE_OCTET_STRING, "IP_RTC");

    // DB parameter defaults handled by ensure_db_parameters()

    // Voltage (Float32)
    ensure_dlms_value(IP.data[IP_VOLTAGE], DLMS_DATA_TYPE_FLOAT32, "IP_VOLTAGE");

    // Phase Current (Float32)
    ensure_dlms_value(IP.data[IP_PHASE_CURRENT], DLMS_DATA_TYPE_FLOAT32,
                      "IP_PHASE_CURRENT");

    // Neutral Current (Float32)
    ensure_dlms_value(IP.data[IP_NEUTRAL_CURRENT], DLMS_DATA_TYPE_FLOAT32,
                      "IP_NEUTRAL_CURRENT");

    // Signed Power Factor (Float32)
    ensure_dlms_value(IP.data[IP_SIGNED_POWER_FACTOR], DLMS_DATA_TYPE_FLOAT32,
                      "IP_SIGNED_POWER_FACTOR");

    // Frequency (Float32)
    ensure_dlms_value(IP.data[IP_FREQUENCY], DLMS_DATA_TYPE_FLOAT32,
                      "IP_FREQUENCY");

    // Apparent Power (Float32)
    ensure_dlms_value(IP.data[IP_APPARENT_POWER], DLMS_DATA_TYPE_FLOAT32,
                      "IP_APPARENT_POWER");

    // Active Power (Float32)
    ensure_dlms_value(IP.data[IP_ACTIVE_POWER], DLMS_DATA_TYPE_FLOAT32,
                      "IP_ACTIVE_POWER");

    // Cumulative Energy Import (kWh) (Float32)
    ensure_dlms_value(IP.data[IP_CUMULATIVE_ENERGY_IMPORT_KWH],
                      DLMS_DATA_TYPE_FLOAT32, "IP_CUMULATIVE_ENERGY_IMPORT_KWH");

    // Cumulative Energy Import (kVAh) (Float32)
    ensure_dlms_value(IP.data[IP_CUMULATIVE_ENERGY_IMPORT_KVAH],
                      DLMS_DATA_TYPE_FLOAT32, "IP_CUMULATIVE_ENERGY_IMPORT_KVAH");

    // Maximum Demand kW (Float32)
    ensure_dlms_value(IP.data[IP_MAXIMUM_DEMAND_KW], DLMS_DATA_TYPE_FLOAT32,
                      "IP_MAXIMUM_DEMAND_KW");

    // Maximum Demand kVA (Float32)
    ensure_dlms_value(IP.data[IP_MAXIMUM_DEMAND_KVA], DLMS_DATA_TYPE_FLOAT32,
                      "IP_MAXIMUM_DEMAND_KVA");

    // Cumulative Power On Duration (Float32)
    ensure_dlms_value(IP.data[IP_CUMULATIVE_POWER_ON], DLMS_DATA_TYPE_FLOAT32,
                      "IP_CUMULATIVE_POWER_ON");

    // Cumulative Tamper Count (Float32)
    ensure_dlms_value(IP.data[IP_CUMULATIVE_TAMPER_COUNT], DLMS_DATA_TYPE_FLOAT32,
                      "IP_CUMULATIVE_TAMPER_COUNT");

    // Cumulative Billing Count (Float32)
    ensure_dlms_value(IP.data[IP_CUMULATIVE_BILLING_COUNT],
                      DLMS_DATA_TYPE_FLOAT32, "IP_CUMULATIVE_BILLING_COUNT");

    // Cumulative Programming Count (Float32)
    ensure_dlms_value(IP.data[IP_CUMULATIVE_PROGRAMMING_COUNT],
                      DLMS_DATA_TYPE_FLOAT32, "IP_CUMULATIVE_PROGRAMMING_COUNT");

    // Cumulative Energy Export (kWh) (Float32)
    ensure_dlms_value(IP.data[IP_CUMULATIVE_ENERGY_EXPORT_KWH],
                      DLMS_DATA_TYPE_FLOAT32, "IP_CUMULATIVE_ENERGY_EXPORT_KWH");

    // Cumulative Energy Export (kVAh) (Float32)
    ensure_dlms_value(IP.data[IP_CUMULATIVE_ENERGY_EXPORT_KVAH],
                      DLMS_DATA_TYPE_FLOAT32, "IP_CUMULATIVE_ENERGY_EXPORT_KVAH");

    // Load Limit Function Status (Boolean)
    ensure_dlms_value(IP.data[IP_LOAD_LIMIT_FUNCTION_STATUS],
                      DLMS_DATA_TYPE_BOOLEAN, "IP_LOAD_LIMIT_FUNCTION_STATUS");

    // Load Limit Value kW (Float32)
    ensure_dlms_value(IP.data[IP_LOAD_LIMIT_VALUE_KW], DLMS_DATA_TYPE_FLOAT32,
                      "IP_LOAD_LIMIT_VALUE_KW");

    // Maximum Demand kW Date Time (Octet String, optional)
    if (IP.data.find(IP_MAXIMUM_DEMAND_KW_DATE_TIME) != IP.data.end())
    {
        ensure_dlms_value(IP.data[IP_MAXIMUM_DEMAND_KW_DATE_TIME],
                          DLMS_DATA_TYPE_OCTET_STRING,
                          "IP_MAXIMUM_DEMAND_KW_DATE_TIME");
    }

    // Maximum Demand kVA Date Time (Octet String, optional)
    if (IP.data.find(IP_MAXIMUM_DEMAND_KVA_DATE_TIME) != IP.data.end())
    {
        ensure_dlms_value(IP.data[IP_MAXIMUM_DEMAND_KVA_DATE_TIME],
                          DLMS_DATA_TYPE_OCTET_STRING,
                          "IP_MAXIMUM_DEMAND_KVA_DATE_TIME");
    }
}

int Client::validate_DLP_for_db()
{
    ensure_db_parameters(); // still needed for other DB-related setups

    // Check each required DLP field
    if (DLP.data[DLP_RTC].empty() ||
        DLP.data[DLP_RTC][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("DLP_RTC data empty or NONE\n");
        return FAILURE;
    }

    if (DLP.data[DLP_CUMULATIVE_ENERGY_EXPORT_KWH].empty() ||
        DLP.data[DLP_CUMULATIVE_ENERGY_EXPORT_KWH][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("DLP_CUMULATIVE_ENERGY_EXPORT_KWH data empty or NONE\n");
        return FAILURE;
    }

    if (DLP.data[DLP_CUMULATIVE_ENERGY_EXPORT_KVAH].empty() ||
        DLP.data[DLP_CUMULATIVE_ENERGY_EXPORT_KVAH][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("DLP_CUMULATIVE_ENERGY_EXPORT_KVAH data empty or NONE\n");
        return FAILURE;
    }

    if (DLP.data[DLP_CUMULATIVE_ENERGY_IMPORT_KWH].empty() ||
        DLP.data[DLP_CUMULATIVE_ENERGY_IMPORT_KWH][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("DLP_CUMULATIVE_ENERGY_IMPORT_KWH data empty or NONE\n");
        return FAILURE;
    }

    if (DLP.data[DLP_CUMULATIVE_ENERGY_IMPORT_KVAH].empty() ||
        DLP.data[DLP_CUMULATIVE_ENERGY_IMPORT_KVAH][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("DLP_CUMULATIVE_ENERGY_IMPORT_KVAH data empty or NONE\n");
        return FAILURE;
    }

    // All fields are present and have a valid type
    return SUCCESS;
}

void Client::validate_BLP_for_db()
{
    ensure_db_parameters();
    if (BLP.data[BLP_RTC].empty() ||
        BLP.data[BLP_RTC][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "BLP_RTC data empty or NONE, assigning default empty octet string\n");
        DLMSValue val;
        val.setOctetString({});
        BLP.data[BLP_RTC].push_back(val);
    }
    if (BLP.data[BLP_AVERAGE_VOLTAGE].empty() ||
        BLP.data[BLP_AVERAGE_VOLTAGE][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "BLP_AVERAGE_VOLTAGE data empty or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        BLP.data[BLP_AVERAGE_VOLTAGE].push_back(val);
    }
    if (BLP.data[BLP_BLOCK_ENERGY_IMPORT_KWH].empty() ||
        BLP.data[BLP_BLOCK_ENERGY_IMPORT_KWH][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("BLP_BLOCK_ENERGY_IMPORT_KWH data empty or NONE, "
                            "assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        BLP.data[BLP_BLOCK_ENERGY_IMPORT_KWH].push_back(val);
    }
    if (BLP.data[BLP_BLOCK_ENERGY_IMPORT_KVAH].empty() ||
        BLP.data[BLP_BLOCK_ENERGY_IMPORT_KVAH][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("BLP_BLOCK_ENERGY_IMPORT_KVAH data empty or NONE, "
                            "assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        BLP.data[BLP_BLOCK_ENERGY_IMPORT_KVAH].push_back(val);
    }
    if (BLP.data[BLP_BLOCK_ENERGY_EXPORT_KWH].empty() ||
        BLP.data[BLP_BLOCK_ENERGY_EXPORT_KWH][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("BLP_BLOCK_ENERGY_EXPORT_KWH data empty or NONE, "
                            "assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        BLP.data[BLP_BLOCK_ENERGY_EXPORT_KWH].push_back(val);
    }
    if (BLP.data[BLP_BLOCK_ENERGY_EXPORT_KVAH].empty() ||
        BLP.data[BLP_BLOCK_ENERGY_EXPORT_KVAH][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("BLP_BLOCK_ENERGY_EXPORT_KVAH data empty or NONE, "
                            "assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        BLP.data[BLP_BLOCK_ENERGY_EXPORT_KVAH].push_back(val);
    }
    if (BLP.data[BLP_AVERAGE_CURRENT].empty() ||
        BLP.data[BLP_AVERAGE_CURRENT][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "BLP_AVERAGE_CURRENT data empty or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        BLP.data[BLP_AVERAGE_CURRENT].push_back(val);
    }
    // DB parameter defaults handled by ensure_db_parameters()
}

void Client::validate_BH_for_db()
{
    // Ensure DB params are initialized (meter_serial_no, meter_mac_address,
    // gateway_id, last_download_time)
    ensure_db_parameters();

    // Helper lambda to ensure DLMSValue vector has at least one valid entry
    auto ensure_dlms_value = [this](std::vector<DLMSValue> &data,
                                    DLMSDataType type, float fval = 0.0f,
                                    std::vector<uint8_t> octet = {})
    {
        if (data.empty() || data[0].type == DLMS_DATA_TYPE_NONE)
        {
            std::string param_name;
            switch (type)
            {
            case DLMS_DATA_TYPE_OCTET_STRING:
                param_name = "octet string";
                break;
            case DLMS_DATA_TYPE_FLOAT32:
                param_name = "float32";
                break;
            default:
                param_name = "unknown";
                break;
            }
            this->print_and_log("BH.data %s empty or NONE, assigning default value\n",
                                param_name.c_str());

            DLMSValue val;
            switch (type)
            {
            case DLMS_DATA_TYPE_OCTET_STRING:
                val.setOctetString(octet);
                break;
            case DLMS_DATA_TYPE_FLOAT32:
                val.setFloat32(fval);
                break;
            default:
                val.setFloat32(0.0f);
                break;
            }
            data.push_back(val);
        }
    };

    // Billing Date Import Mode
    ensure_dlms_value(BH.data[BHP_BILLING_DATE_IMPORT_MODE],
                      DLMS_DATA_TYPE_OCTET_STRING);

    // Average Power Factor for Billing Period
    ensure_dlms_value(BH.data[BHP_AVERAGE_POWER_FACTOR_FOR_BILLING_PERIOD],
                      DLMS_DATA_TYPE_FLOAT32);

    // Cumulative Energy Import (kWh)
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_IMPORT_KWH],
                      DLMS_DATA_TYPE_FLOAT32);

    // Cumulative Energy Import (kVAh)
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_IMPORT_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);

    // Cumulative Energy Export (kWh)
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_EXPORT_KWH],
                      DLMS_DATA_TYPE_FLOAT32);

    // Cumulative Energy Export (kVAh)
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_EXPORT_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);

    // Max Demand kW
    ensure_dlms_value(BH.data[BHP_MD_KW], DLMS_DATA_TYPE_FLOAT32);

    // Max Demand kVA
    ensure_dlms_value(BH.data[BHP_MD_KVA], DLMS_DATA_TYPE_FLOAT32);

    // MD kW Date and Time
    ensure_dlms_value(BH.data[BHP_MD_KW_DATE_AND_TIME],
                      DLMS_DATA_TYPE_OCTET_STRING);

    // MD kVA Date and Time
    ensure_dlms_value(BH.data[BHP_MD_KVA_DATE_AND_TIME],
                      DLMS_DATA_TYPE_OCTET_STRING);

    // Cumulative Energy for TZ1–TZ8 (kWh)
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ1_KWH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ2_KWH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ3_KWH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ4_KWH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ5_KWH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ6_KWH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ7_KWH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ8_KWH],
                      DLMS_DATA_TYPE_FLOAT32);

    // Cumulative Energy for TZ1–TZ8 (kVAh)
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ1_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ2_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ3_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ4_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ5_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ6_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ7_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);
    ensure_dlms_value(BH.data[BHP_CUMULATIVE_ENERGY_TZ8_KVAH],
                      DLMS_DATA_TYPE_FLOAT32);

    // Billing Power On Duration
    ensure_dlms_value(BH.data[BHP_BILLING_POWER_ON_DURATION],
                      DLMS_DATA_TYPE_FLOAT32);
}

void Client::validate_voltage_event_for_db()
{
    ensure_db_parameters();
    if (voltage_event.data[EVENT_DATA_INDEX_RTC].empty() ||
        voltage_event.data[EVENT_DATA_INDEX_RTC][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("voltage_event RTC data empty or NONE, assigning "
                            "default empty octet string\n");
        DLMSValue val;
        val.setOctetString({});
        voltage_event.data[EVENT_DATA_INDEX_RTC].push_back(val);
    }
    if (voltage_event.data[EVENT_DATA_INDEX_EVENT_CODE].empty() ||
        voltage_event.data[EVENT_DATA_INDEX_EVENT_CODE][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "voltage_event EVENT_CODE data empty or NONE, assigning default 0\n");
        DLMSValue val;
        val.setUint8(0);
        voltage_event.data[EVENT_DATA_INDEX_EVENT_CODE].push_back(val);
    }
    if (voltage_event.data[EVENT_DATA_INDEX_CURRENT].empty() ||
        voltage_event.data[EVENT_DATA_INDEX_CURRENT][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "voltage_event CURRENT data empty or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        voltage_event.data[EVENT_DATA_INDEX_CURRENT].push_back(val);
    }
    if (voltage_event.data[EVENT_DATA_INDEX_VOLTAGE].empty() ||
        voltage_event.data[EVENT_DATA_INDEX_VOLTAGE][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "voltage_event VOLTAGE data empty or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        voltage_event.data[EVENT_DATA_INDEX_VOLTAGE].push_back(val);
    }
    if (voltage_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR].empty() ||
        voltage_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("voltage_event SIGNED_POWER_FACTOR data empty or NONE, "
                            "assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        voltage_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR].push_back(val);
    }
    if (voltage_event.data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH]
            .empty() ||
        voltage_event.data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH][0]
                .type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("voltage_event CUMULATIVE_ENERGY_IMPORT_KWH data empty "
                            "or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        voltage_event.data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH].push_back(
            val);
    }
    if (voltage_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT].empty() ||
        voltage_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("voltage_event CUMULATIVE_TAMPER_COUNT data empty or "
                            "NONE, assigning default 0.0\n");
        DLMSValue val;
        val.setFloat64(0.0);
        voltage_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT].push_back(val);
    }
    // DB parameter defaults handled by ensure_db_parameters()
}

void Client::validate_current_event_for_db()
{
    ensure_db_parameters();
    if (current_event.data[EVENT_DATA_INDEX_RTC].empty() ||
        current_event.data[EVENT_DATA_INDEX_RTC][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("current_event RTC data empty or NONE, assigning "
                            "default empty octet string\n");
        DLMSValue val;
        val.setOctetString({});
        current_event.data[EVENT_DATA_INDEX_RTC].push_back(val);
    }
    if (current_event.data[EVENT_DATA_INDEX_EVENT_CODE].empty() ||
        current_event.data[EVENT_DATA_INDEX_EVENT_CODE][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "current_event EVENT_CODE data empty or NONE, assigning default 0\n");
        DLMSValue val;
        val.setUint8(0);
        current_event.data[EVENT_DATA_INDEX_EVENT_CODE].push_back(val);
    }
    if (current_event.data[EVENT_DATA_INDEX_CURRENT].empty() ||
        current_event.data[EVENT_DATA_INDEX_CURRENT][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "current_event CURRENT data empty or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        current_event.data[EVENT_DATA_INDEX_CURRENT].push_back(val);
    }
    if (current_event.data[EVENT_DATA_INDEX_VOLTAGE].empty() ||
        current_event.data[EVENT_DATA_INDEX_VOLTAGE][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "current_event VOLTAGE data empty or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        current_event.data[EVENT_DATA_INDEX_VOLTAGE].push_back(val);
    }
    if (current_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR].empty() ||
        current_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("current_event SIGNED_POWER_FACTOR data empty or NONE, "
                            "assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        current_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR].push_back(val);
    }
    if (current_event.data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH]
            .empty() ||
        current_event.data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH][0]
                .type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("current_event CUMULATIVE_ENERGY_IMPORT_KWH data empty "
                            "or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        current_event.data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH].push_back(
            val);
    }
    if (current_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT].empty() ||
        current_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("current_event CUMULATIVE_TAMPER_COUNT data empty or "
                            "NONE, assigning default 0.0\n");
        DLMSValue val;
        val.setFloat64(0.0);
        current_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT].push_back(val);
    }
    // DB parameter defaults handled by ensure_db_parameters()
}

void Client::validate_other_event_for_db()
{
    ensure_db_parameters();
    if (other_event.data[EVENT_DATA_INDEX_RTC].empty() ||
        other_event.data[EVENT_DATA_INDEX_RTC][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("other_event RTC data empty or NONE, assigning default "
                            "empty octet string\n");
        DLMSValue val;
        val.setOctetString({});
        other_event.data[EVENT_DATA_INDEX_RTC].push_back(val);
    }
    if (other_event.data[EVENT_DATA_INDEX_EVENT_CODE].empty() ||
        other_event.data[EVENT_DATA_INDEX_EVENT_CODE][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "other_event EVENT_CODE data empty or NONE, assigning default 0\n");
        DLMSValue val;
        val.setUint8(0);
        other_event.data[EVENT_DATA_INDEX_EVENT_CODE].push_back(val);
    }
    if (other_event.data[EVENT_DATA_INDEX_CURRENT].empty() ||
        other_event.data[EVENT_DATA_INDEX_CURRENT][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "other_event CURRENT data empty or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        other_event.data[EVENT_DATA_INDEX_CURRENT].push_back(val);
    }
    if (other_event.data[EVENT_DATA_INDEX_VOLTAGE].empty() ||
        other_event.data[EVENT_DATA_INDEX_VOLTAGE][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "other_event VOLTAGE data empty or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        other_event.data[EVENT_DATA_INDEX_VOLTAGE].push_back(val);
    }
    if (other_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR].empty() ||
        other_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("other_event SIGNED_POWER_FACTOR data empty or NONE, "
                            "assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        other_event.data[EVENT_DATA_INDEX_SIGNED_POWER_FACTOR].push_back(val);
    }
    if (other_event.data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH].empty() ||
        other_event.data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("other_event CUMULATIVE_ENERGY_IMPORT_KWH data empty "
                            "or NONE, assigning default 0.0f\n");
        DLMSValue val;
        val.setFloat32(0.0f);
        other_event.data[EVENT_DATA_INDEX_CUMULATIVE_ENERGY_IMPORT_KWH].push_back(
            val);
    }
    if (other_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT].empty() ||
        other_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("other_event CUMULATIVE_TAMPER_COUNT data empty or "
                            "NONE, assigning default 0.0\n");
        DLMSValue val;
        val.setFloat64(0.0);
        other_event.data[EVENT_DATA_INDEX_CUMULATIVE_TAMPER_COUNT].push_back(val);
    }
    // DB parameter defaults handled by ensure_db_parameters()
}

void Client::validate_power_event_for_db()
{
    ensure_db_parameters();
    if (power_event.data[EVENT_DATA_INDEX_RTC].empty() ||
        power_event.data[EVENT_DATA_INDEX_RTC][0].type == DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("power_event RTC data empty or NONE, assigning default "
                            "empty octet string\n");
        DLMSValue val;
        val.setOctetString({});
        power_event.data[EVENT_DATA_INDEX_RTC].push_back(val);
    }
    if (power_event.data[EVENT_DATA_INDEX_EVENT_CODE].empty() ||
        power_event.data[EVENT_DATA_INDEX_EVENT_CODE][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log(
            "power_event EVENT_CODE data empty or NONE, assigning default 0\n");
        DLMSValue val;
        val.setUint8(0);
        power_event.data[EVENT_DATA_INDEX_EVENT_CODE].push_back(val);
    }
    // DB parameter defaults handled by ensure_db_parameters()
}

void Client::validate_transaction_event_for_db()
{
    ensure_db_parameters();
    if (transaction_event.data[EVENT_DATA_INDEX_RTC].empty() ||
        transaction_event.data[EVENT_DATA_INDEX_RTC][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("transaction_event RTC data empty or NONE, assigning "
                            "default empty octet string\n");
        DLMSValue val;
        val.setOctetString({});
        transaction_event.data[EVENT_DATA_INDEX_RTC].push_back(val);
    }
    if (transaction_event.data[EVENT_DATA_INDEX_EVENT_CODE].empty() ||
        transaction_event.data[EVENT_DATA_INDEX_EVENT_CODE][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("transaction_event EVENT_CODE data empty or NONE, "
                            "assigning default 0\n");
        DLMSValue val;
        val.setUint8(0);
        transaction_event.data[EVENT_DATA_INDEX_EVENT_CODE].push_back(val);
    }
    // DB parameter defaults handled by ensure_db_parameters()
}

void Client::validate_non_rollover_event_for_db()
{
    ensure_db_parameters();
    if (non_roll_over_event.data[EVENT_DATA_INDEX_RTC].empty() ||
        non_roll_over_event.data[EVENT_DATA_INDEX_RTC][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("non_roll_over_event RTC data empty or NONE, assigning "
                            "default empty octet string\n");
        DLMSValue val;
        val.setOctetString({});
        non_roll_over_event.data[EVENT_DATA_INDEX_RTC].push_back(val);
    }
    if (non_roll_over_event.data[EVENT_DATA_INDEX_EVENT_CODE].empty() ||
        non_roll_over_event.data[EVENT_DATA_INDEX_EVENT_CODE][0].type ==
            DLMS_DATA_TYPE_NONE)
    {
        this->print_and_log("non_roll_over_event EVENT_CODE data empty or NONE, "
                            "assigning default 0\n");
        DLMSValue val;
        val.setUint8(0);
        non_roll_over_event.data[EVENT_DATA_INDEX_EVENT_CODE].push_back(val);
    }
    // DB parameter defaults handled by ensure_db_parameters()
}

void Client::validate_control_event_for_db()
{
    ensure_db_parameters();
    if (control_event.data[EVENT_DATA_INDEX_RTC].empty())
    {
        DLMSValue val;
        val.setUint32(0);
        control_event.data[EVENT_DATA_INDEX_RTC].push_back(val);
    }
    if (control_event.data[EVENT_DATA_INDEX_EVENT_CODE].empty())
    {
        DLMSValue val;
        val.setUint8(0);
        control_event.data[EVENT_DATA_INDEX_EVENT_CODE].push_back(val);
    }
    // DB parameter defaults handled by ensure_db_parameters()
}

// Helper: ensure common DB string parameters have safe defaults
void Client::ensure_db_parameters()
{
    if (DB_parameter.meter_serial_no.empty())
    {
        this->print_and_log(
            "DB_parameter.meter_serial_no empty, setting to empty string\n");
        DB_parameter.meter_serial_no = "";
    }
    if (DB_parameter.meter_mac_address.empty())
    {
        this->print_and_log(
            "DB_parameter.meter_mac_address empty, setting to empty string\n");
        DB_parameter.meter_mac_address = "";
    }
    if (DB_parameter.gateway_id.empty())
    {
        this->print_and_log(
            "DB_parameter.gateway_id empty, setting to empty string\n");
        DB_parameter.gateway_id = "";
    }
    if (DB_parameter.last_download_time.empty())
    {
        this->print_and_log(
            "DB_parameter.last_download_time empty, setting to empty string\n");
        DB_parameter.last_download_time = "";
    }
}

uint32_t Client::extract_u32_reversed(const OtaCmdResponse *response,
                                      uint8_t offset, uint8_t data_off)
{
    return (static_cast<uint32_t>(response->data[offset + data_off + 3]) << 24) |
           (static_cast<uint32_t>(response->data[offset + data_off + 2]) << 16) |
           (static_cast<uint32_t>(response->data[offset + data_off + 1]) << 8) |
           (static_cast<uint32_t>(response->data[offset + data_off]));
}

#if 0
void Client::mark_hes_cycle_done(void)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    if (this->hes_state.current_cycle_id >= 0)
    {
        this->hes_state.done_mask |= (1 << this->hes_state.current_cycle_id);
        this->hes_state.current_cycle_id = -1;
    }
}

#else

void Client::mark_hes_cycle_done(void)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    if (this->hes_state.current_cycle_id >= 0)
    {
        int completed_cycle = this->hes_state.current_cycle_id;
        this->hes_state.done_mask |= (1 << completed_cycle);
        this->hes_state.current_cycle_id = -1;

        this->print_and_log("Marked HES cycle %d done, done_mask=0x%X\n",
                            completed_cycle, this->hes_state.done_mask);

        // If the current minute already belongs to a new cycle which is not done
        // yet, also mark it as completed since the activity consumed into it.
        time_t now = time(nullptr);
        tm timeinfo{};
        localtime_r(&now, &timeinfo);
        int new_cycle = get_cycle_id_from_minute(timeinfo.tm_min);

        if (new_cycle >= 0 && new_cycle != completed_cycle)
        {
            if (!(this->hes_state.done_mask & (1 << new_cycle)))
            {
                this->hes_state.done_mask |= (1 << new_cycle);
                this->print_and_log(
                    "Also marked current-minute cycle %d done, done_mask=0x%X\n",
                    new_cycle, this->hes_state.done_mask);
            }
            else
            {
                this->print_and_log("Current-minute cycle %d already marked done\n",
                                    new_cycle);
            }
        }
    }
}
#endif

int Client::get_cycle_id_from_minute(int minute)
{
    if (minute >= 6 && minute <= 7)
        return 0;
    if (minute >= 18 && minute <= 20)
        return 1;
    if (minute >= 33 && minute <= 35)
        return 2;
    if (minute >= 48 && minute <= 50)
        return 3;
    return -1;
}

int Client::client_hes_cycle_schedule(void)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    time_t now = time(nullptr);
    tm timeinfo{};
    localtime_r(&now, &timeinfo);

    int minute = timeinfo.tm_min;
    int hour = timeinfo.tm_hour;

    if (this->hes_state.last_hour != hour)
    {
        this->hes_state.last_hour = hour;
        this->hes_state.done_mask = 0;
        this->hes_state.current_cycle_id = -1;
    }

    int cycle_id = get_cycle_id_from_minute(minute);
    if (cycle_id < 0)
        return FAILURE;

    if (this->hes_state.done_mask & (1 << cycle_id))
        return FAILURE;

    this->hes_state.current_cycle_id = cycle_id;

    return SUCCESS;
}

int Client::hes_start_cycle_activiy(const char *gateway_id)
{
    this->client_get_time(this->time_str, 2);
    this->print_and_log("[%s] %s start\n", this->time_str.c_str(), __FUNCTION__);

    // Set client receive timeout to 12 seconds
    this->set_recv_timeout_for_client(DLMS_PROFILE_TIMEOUT);

    std::map<std::array<uint8_t, 8>, NodeInfo> nodes_info{};

    // ===== NEW: block HES cycle while activation is pending =====
    if (this->has_pending_activation())
    {
        this->print_and_log("[%s] ⚠️ Activation pending for %s. "
                            "HES cycle activity BLOCKED.\n",
                            __FUNCTION__, gateway_id);
        return FAILURE;
    }

    if (check_fuota_status_flag(this->gateway_id) != SUCCESS)
    {
        return FAILURE;
    }

    this->load_cycle_config_for_gateway(this->gateway_id); // Load cycle config (DB primary, config.json fallback)
    this->hes_cycle_activity_config = this->cycle_config.hes_cycle_activity_enable;

    this->print_and_log("[%s] hes_cycle_activity=%d (source=%s) for gateway %s\n", __FUNCTION__, this->hes_cycle_activity_config, this->cycle_config.loaded_from_db ? "DB" : "config.json", gateway_id);

    if (this->hes_cycle_activity_config == 1)
    {

        this->stateInfo.targetState = ClientTargetState::PULL;

        // Set HES sync time to 1 (in progress)
        if (this->insert_update_hes_nms_sync_time(gateway_id, 1) != SUCCESS)
        {
            this->print_and_log("Failed to insert/update HES sync time\n");
            return FAILURE;
        }

        // Update gateway details
        this->update_gateway_details(gateway_id);

        // Build node list from DB
        this->build_node_list_from_db(nodes_info, gateway_id);

        // Pull missing info for all nodes
        int ret = this->pull_missing_info_for_all_nodes(nodes_info);

        this->stateInfo.targetState = ClientTargetState::IDLE;

        // Set HES sync time to 0 (done)
        this->insert_update_hes_nms_sync_time(gateway_id, 0);
        this->insert_cycle_activity_record(gateway_id, "HES_CYCLE", 1, "HES cycle activity completed successfully");
        return ret;
    }
    else
    {
        this->print_and_log("⚠️HES cycle activity configuration is not enabled\n");
    }

    return SUCCESS;
}

// Load cycle config for the gateway, with DB as primary source and config.json as fallback(30/04/26)
void Client::load_cycle_config_for_gateway(const char *gw_id)
{
    this->print_and_log("[%s] Loading cycle config for gateway: %s\n",
                        __FUNCTION__, gw_id);

    // ── Attempt to load from DB table "gateway_cycle_config" ────────────────
    bool loaded = this->load_cycle_config_from_db(gw_id, this->cycle_config, *this);

    if (!loaded)
    {
        // ── Fallback: read from config.json (HES_config section) ────────────
        this->print_and_log(
            "[%s] No DB row for gateway %s – falling back to config.json\n",
            __FUNCTION__, gw_id);

        try
        {
            this->cycle_config.hes_cycle_activity_enable =
                Utility::readConfig<uint8_t>("HES_config.hes_cycle_activity_enable");
            this->cycle_config.ip_pull_every_n_cycles =
                Utility::readConfig<uint8_t>("HES_config.ip_pull_every_n_cycles");
            this->cycle_config.bhl_pull_every_n_cycles =
                Utility::readConfig<uint8_t>("HES_config.bhl_pull_every_n_cycles");
            this->cycle_config.dlp_pull_every_n_cycles =
                Utility::readConfig<uint8_t>("HES_config.dlp_pull_every_n_cycles");
            this->cycle_config.blp_pull_every_n_cycles =
                Utility::readConfig<uint8_t>("HES_config.blp_pull_every_n_cycles");
            this->cycle_config.tamper_pull_every_n_cycles =
                Utility::readConfig<uint8_t>("HES_config.tamper_pull_every_n_cycles");
            this->cycle_config.scaler_pull_every_n_cycles =
                Utility::readConfig<uint8_t>("HES_config.scaler_pull_every_n_cycles");
            this->cycle_config.ifv_pull_every_n_cycles =
                Utility::readConfig<uint8_t>("HES_config.ifv_pull_every_n_cycles");
            this->cycle_config.nameplate_pull_every_n_cycles =
                Utility::readConfig<uint8_t>("HES_config.nameplate_pull_every_n_cycles");
        }
        catch (const std::exception &e)
        {
            this->print_and_log(
                "[%s] config.json read error: %s – keeping struct defaults\n",
                __FUNCTION__, e.what());
            // CycleConfig struct defaults are already set (safe values)
        }

        this->cycle_config.loaded_from_db = false;
    }

    // ── Load dynamic cycle counters from separate table ─────────────────────
    if (this->load_cycle_counters_from_db(gw_id, this->cycle_config) != SUCCESS)
    {
        this->print_and_log(
            "[%s] Failed to load cycle counters for gateway %s, using defaults (0)\n",
            __FUNCTION__, gw_id);
        // Counters already default to 0 in CycleConfig
    }

    // ── Build pull_sequence from pull_order_str ──────────────────────────────
    // parse_pull_order() always returns a non-empty vector: if pull_order_str
    // is empty or contains no valid tokens, we fall back to DEFAULT_PULL_ORDER.
    std::string effective_order = this->cycle_config.pull_order_str.empty()
                                      ? DEFAULT_PULL_ORDER
                                      : this->cycle_config.pull_order_str;

    this->cycle_config.pull_sequence = parse_pull_order(effective_order);

    if (this->cycle_config.pull_sequence.empty())
    {
        this->print_and_log(
            "[%s] pull_order '%s' yielded no valid tokens – "
            "falling back to default order\n",
            __FUNCTION__, effective_order.c_str());
        this->cycle_config.pull_sequence = parse_pull_order(DEFAULT_PULL_ORDER);
    }

    this->print_and_log(
        "[%s] Final pull sequence for gateway %s: [%s] (source=%s)\n",
        __FUNCTION__, gw_id, effective_order.c_str(),
        this->cycle_config.loaded_from_db ? "DB" : "config.json");
    // ── Log the final resolved config ────────────────────────────────────────
    std::string seq_str;
    for (size_t i = 0; i < this->cycle_config.pull_sequence.size(); ++i)
    {
        if (i)
            seq_str += ",";
        seq_str += this->cycle_config.pull_sequence[i];
    }
    this->print_and_log(
        "[%s] Gateway %s cycle config (source=%s):\n"
        "  enable: cycle=%s ip=%s bhl=%s dlp=%s blp=%s "
        "tamper=%s scaler=%s ifv=%s nameplate=%s\n"
        "  every_n: ip=%d bhl=%d dlp=%d blp=%d tamper=%d "
        "scaler=%d ifv=%d nameplate=%d\n"
        "  pull_sequence: [%s]\n",
        __FUNCTION__,
        gw_id,
        this->cycle_config.loaded_from_db ? "DB" : "config.json",

        this->cycle_config.hes_cycle_activity_enable ? "ENABLED" : "DISABLED",

        this->cycle_config.ip_pull_every_n_cycles ? "ENABLED" : "DISABLED",
        this->cycle_config.bhl_pull_every_n_cycles ? "ENABLED" : "DISABLED",
        this->cycle_config.dlp_pull_every_n_cycles ? "ENABLED" : "DISABLED",
        this->cycle_config.blp_pull_every_n_cycles ? "ENABLED" : "DISABLED",
        this->cycle_config.tamper_pull_every_n_cycles ? "ENABLED" : "DISABLED",
        this->cycle_config.scaler_pull_every_n_cycles ? "ENABLED" : "DISABLED",
        this->cycle_config.ifv_pull_every_n_cycles ? "ENABLED" : "DISABLED",
        this->cycle_config.nameplate_pull_every_n_cycles ? "ENABLED" : "DISABLED",

        this->cycle_config.ip_pull_every_n_cycles,
        this->cycle_config.bhl_pull_every_n_cycles,
        this->cycle_config.dlp_pull_every_n_cycles,
        this->cycle_config.blp_pull_every_n_cycles,
        this->cycle_config.tamper_pull_every_n_cycles,
        this->cycle_config.scaler_pull_every_n_cycles,
        this->cycle_config.ifv_pull_every_n_cycles,
        this->cycle_config.nameplate_pull_every_n_cycles,

        seq_str.c_str());
}

// Load cycle config for the gateway, with DB as primary source and config.json as fallback(30/04/26)
// ─────────────────────────────────────────────────────────────────────────────
// Helper: parse a comma-separated pull_order string into a vector of tokens.
// Tokens are trimmed and upper-cased.  Unknown tokens are logged and skipped.
// Known tokens: UNSILENCE | IFV | NP | SCALER | IP | DLP | BLP | BHP | TAMPER
// ─────────────────────────────────────────────────────────────────────────────
std::vector<std::string> Client::parse_pull_order(const std::string &order_str)
{
    this->print_and_log("%s\n", __FUNCTION__);
    static const std::vector<std::string> VALID_TOKENS = {"IFV", "NP", "SP", "IP", "DLP", "BLP", "BHP", "TP"};

    std::vector<std::string> result;
    std::istringstream ss(order_str);
    std::string token;

    while (std::getline(ss, token, ','))
    {
        // Trim whitespace
        token.erase(0, token.find_first_not_of(" \t\r\n"));
        token.erase(token.find_last_not_of(" \t\r\n") + 1);

        // Upper-case
        std::transform(token.begin(), token.end(), token.begin(), ::toupper);

        if (token.empty())
            continue;

        bool known = (std::find(VALID_TOKENS.begin(), VALID_TOKENS.end(), token) !=
                      VALID_TOKENS.end());
        if (known)
            result.push_back(token);
        // unknown tokens are silently skipped (logged by caller)
    }
    return result;
}

void Client::update_gateway_details(const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    this->gateway_details.serial_number = this->mac_from_hex(gateway_id);
    std::memset(&gateway_details.panid[0], 0, 4);
    std::memcpy(&gateway_details.panid[2], &gateway_details.serial_number[6], 2);

    this->print_and_log("Serial number:");
    for (int i = 0; i < 8; i++)
    {
        this->print_and_log(" %02X", gateway_details.serial_number[i]);
    }
    this->print_and_log("\n");

    this->print_and_log("pan id:");
    for (int i = 0; i < 4; i++)
    {
        this->print_and_log(" %02X", gateway_details.panid[i]);
    }
    this->print_and_log("\n");
}

void Client::build_node_list_from_db(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info,
    const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // Gateway node
    this->add_gateway_node_to_map_list(nodes_info, gateway_id);

    // Routers list and primary path from source route network table
    this->get_nodes_info_from_src_route_network_db(nodes_info, gateway_id);

    // Alternate path from alternate source route network
    this->get_alternate_path_for_all_nodes(nodes_info, gateway_id);

    // Get all missing cycle information (Nameplate, Scalars, IFV, IP, BLP, DLP,
    // BHP)
    this->get_missing_info_for_all_nodes(nodes_info, gateway_id);
}

void Client::add_gateway_node_to_map_list(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info,
    const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::array<uint8_t, 8> gateway_mac = PullData::mac_from_hex(gateway_id);

    NodeInfo gateway_node{};
    gateway_node.node_mac_address = gateway_mac;
    gateway_node.primary_path.hop_count = 0;
    gateway_node.primary_path.path.clear();
    gateway_node.alternate_paths.clear(); // Clear alternate paths
    for (int i = 8; i < 16; i += 2)       // skip first 8 hex chars "3CC1F601"
    {
        std::string byte_str(gateway_id + i, 2);
        gateway_node.primary_path.path.push_back(
            static_cast<uint8_t>(std::stoi(byte_str, nullptr, 16)));
    }

    this->print_and_log("Gateway node %s with %d hop ", gateway_id,
                        gateway_node.primary_path.hop_count);

    this->print_and_log("Path:");
    for (uint8_t b : gateway_node.primary_path.path)
        this->print_and_log(" %02X", b);
    this->print_and_log("\n");

    nodes_info[gateway_mac] = std::move(gateway_node);

    return;
}

void Client::get_alternate_path_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info,
    const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    const std::array<uint8_t, 8> GATEWAY_MAC = PullData::mac_from_hex(gateway_id);

    for (auto &kv : nodes_info)
    {
        const std::array<uint8_t, 8> &mac = kv.first;
        NodeInfo &node = kv.second;

        if (mac == GATEWAY_MAC)
        {
            this->print_and_log("Skipping gateway for alternate path\n");
            continue;
        }

        if (get_alternate_path_for_node(node, gateway_id))
        {
            this->print_and_log("Alternate path added for node %s\n",
                                Utility::mac_to_string(mac.data()).c_str());
        }
        else
        {
            this->print_and_log("Alternate path NOT found for node %s\n",
                                Utility::mac_to_string(mac.data()).c_str());
        }
    }
}

void Client::get_missing_info_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info,
    const char *gateway_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto &kv : nodes_info)
    {
        const std::array<uint8_t, 8> &mac = kv.first;
        NodeInfo &node = kv.second;

        char mac_hex[17] = {0};
        PullData::mac_to_hex(mac, mac_hex);
        this->print_and_log("Get missing info for node: %s\n", mac_hex);

        node.missing_info.missing_ip_cycles =
            this->get_last_hour_missing_ip_cycles_for_node(node.node_mac_address,
                                                           gateway_id);

        node.missing_info.is_blp_available =
            this->is_blp_available_last_hour(node.node_mac_address, gateway_id);
        this->print_and_log(
            "BLP: %s\n", node.missing_info.is_blp_available ? "Exists" : "Missing");

        node.missing_info.is_dlp_available =
            this->is_dlp_available_previous_day(node.node_mac_address, gateway_id);
        this->print_and_log(
            "DLP: %s\n", node.missing_info.is_dlp_available ? "Exists" : "Missing");

        node.missing_info.is_bhp_available = this->is_bhp_available_previous_month(
            node.node_mac_address, gateway_id);
        this->print_and_log(
            "BHP: %s\n", node.missing_info.is_bhp_available ? "Exists" : "Missing");

        node.missing_info.is_name_plate_available =
            this->is_nameplate_available(node.node_mac_address);
        this->print_and_log("Nameplate: %s\n",
                            node.missing_info.is_name_plate_available ? "Exists"
                                                                      : "Missing");

        node.missing_info.is_scalar_available =
            this->is_scalar_profile_available(node.node_mac_address);
        this->print_and_log("Scalar profile: %s\n",
                            node.missing_info.is_scalar_available ? "Exists"
                                                                  : "Missing");

        node.missing_info.is_silenced =
            this->is_node_silenced(node.node_mac_address, gateway_id);
        this->print_and_log("Node silenced: %s\n",
                            node.missing_info.is_silenced ? "Yes" : "No");

        node.missing_info.verify_ifv_presence =
            is_ifv_available_for_node(node.node_mac_address, gateway_id);
        this->print_and_log("IFV: %s\n", node.missing_info.verify_ifv_presence
                                             ? "Exists/Entry not present"
                                             : "Missing");
        node.missing_info.verify_meter_firmware_version =
            is_meter_fv_available_for_node(node.node_mac_address, gateway_id);
        this->print_and_log("MFV : %s\n", node.missing_info.verify_meter_firmware_version
                                              ? "Exists/Entry not present"
                                              : "Missing");
    }
}

void Client::load_scalar_values_from_db(
    std::array<uint8_t, 8> meter_sl_number)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    char mac_hex[17] = {0};
    PullData::mac_to_hex(meter_sl_number, mac_hex);

    std::string meter_serial_no(&mac_hex[8], 8);
    load_scaler_details_from_db(meter_serial_no, this->gateway_id, this);
}

void Client::load_scalar_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto &kv : nodes_info)
    {
        const std::array<uint8_t, 8> &mac = kv.first;
        NodeInfo &node = kv.second;

        this->print_and_log("Load scalar for node: %s\n",
                            Utility::mac_to_string(mac.data()).c_str());

        this->load_scalar_values_from_db(node.node_mac_address);
    }
}

int Client::pull_missing_info_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->client_get_time(this->time_str, 2);
    this->print_and_log("[%s] %s start\n", this->time_str.c_str(), __FUNCTION__);

    // Log the current counters before processing
    this->print_and_log(
        "[%s] Current cycle counters for gateway %s: ip=%d bhl=%d dlp=%d blp=%d "
        "tamper=%d scaler=%d ifv=%d nameplate=%d\n",
        __FUNCTION__, this->gateway_id,
        this->cycle_config.ip_cycle_counter,
        this->cycle_config.bhl_cycle_counter,
        this->cycle_config.dlp_cycle_counter,
        this->cycle_config.blp_cycle_counter,
        this->cycle_config.tamper_cycle_counter,
        this->cycle_config.scaler_cycle_counter,
        this->cycle_config.ifv_cycle_counter,
        this->cycle_config.nameplate_cycle_counter);

    // ─────────────────────────────────────────────────────────────────────────
    // 1. Unsilence the network (always performed, independent of counters)
    // ─────────────────────────────────────────────────────────────────────────
    if (this->unsilence_all_nodes(nodes_info) != SUCCESS)
    {
        this->stateInfo.currentState = ClientCurrentState::IDLE;
        this->print_and_log("Unsilence all nodes failed\n");
        return FAILURE;
    }

    // ─────────────────────────────────────────────────────────────────────────
    // 2. Iterate over the configured pull sequence and decide per token
    // ─────────────────────────────────────────────────────────────────────────
    this->load_scalar_for_all_nodes(nodes_info);
    for (const auto &token : this->cycle_config.pull_sequence)
    {
        if (this->gatewayStatus == DISCONNECTED || ODM_Flag || FUOTA_flag || Meter_Fuota_flag)
        {
            this->print_and_log("Gateway state invalid, aborting HES cycle\n");
            this->stateInfo.currentState = ClientCurrentState::IDLE;
            if (MySqlDatabase::save_cycle_counters_to_db(this->gateway_id, this->cycle_config) != SUCCESS)
            {
                this->print_and_log("Failed to save cycle counters to DB\n");
                // Not fatal – continue
            }
            else
            {
                this->print_and_log("Cycle counters saved successfully\n");
            }
            return FAILURE;
        }

        // Helper lambda to process one profile
        auto process = [&](const std::string &name,
                           uint8_t &counter,
                           uint8_t every_n,
                           std::function<int()> pull_func) -> bool
        {
            if (every_n == 0)
            {
                this->print_and_log("Profile %s is disabled (every_n=0), skipping\n", name.c_str());
                return true;
            }

            bool do_pull = (counter == 0);
            if (do_pull)
            {
                this->print_and_log("Pulling %s (counter=%d, every_n=%d)\n",
                                    name.c_str(), counter, every_n);
                int ret = pull_func();
                if (ret != SUCCESS)
                {
                    this->stateInfo.targetState = ClientTargetState::IDLE;
                    this->print_and_log("Pull %s FAILED\n", name.c_str());
                    // Continue to next profile even if this one fails
                }
                else
                {
                    this->print_and_log("Pull %s SUCCESS\n", name.c_str());
                }
            }
            else
            {
                this->print_and_log("Skipping %s (counter=%d, every_n=%d)\n",
                                    name.c_str(), counter, every_n);
            }

            // Update counter for next cycle
            counter = (counter + 1) % every_n;
            return true;
        };

        ProfileType type = getProfileType(token);

        switch (type)
        {
        case PROF_IP:
            process("IP", this->cycle_config.ip_cycle_counter,
                    this->cycle_config.ip_pull_every_n_cycles,
                    [&]()
                    { return this->pull_missing_ip_profile_for_all_nodes(nodes_info); });
            break;
        case PROF_BHP:
            process("BHP", this->cycle_config.bhl_cycle_counter,
                    this->cycle_config.bhl_pull_every_n_cycles,
                    [&]()
                    { return this->pull_missing_billing_history_for_all_nodes(nodes_info); });
            break;
        case PROF_DLP:
            process("DLP", this->cycle_config.dlp_cycle_counter,
                    this->cycle_config.dlp_pull_every_n_cycles,
                    [&]()
                    { return this->pull_missing_daily_load_for_all_nodes(nodes_info); });
            break;
        case PROF_BLP:
            process("BLP", this->cycle_config.blp_cycle_counter,
                    this->cycle_config.blp_pull_every_n_cycles,
                    [&]()
                    { return this->pull_missing_block_load_for_all_nodes(nodes_info); });
            break;
        case PROF_TP:
            process("TP", this->cycle_config.tamper_cycle_counter,
                    this->cycle_config.tamper_pull_every_n_cycles,
                    [&]()
                    { return this->pull_missing_events_for_all_nodes(nodes_info); });
            break;
        case PROF_SP:
            process("SP", this->cycle_config.scaler_cycle_counter,
                    this->cycle_config.scaler_pull_every_n_cycles,
                    [&]()
                    {
                        if (fetch_path_record_from_src_route_network_db(this->gateway_id) == FAILURE)
                        {
                            this->print_and_log("Failed to fetch path record for scalar pull\n");
                            return FAILURE;
                        }
                        this->stateInfo.targetState = ClientTargetState::IDLE;
                        if (this->check_for_scalar_profile(this->gateway_id))
                        {
                            int res = this->pull_scalar_profile();
                            while (!pathSrcRouteQueue.empty())
                            {
                                pathSrcRouteQueue.pop();
                            }
                            while (!hesATPathQueue.empty())
                            {
                                hesATPathQueue.pop();
                            }
                            return res;
                        }
                        return SUCCESS;
                    });
            break;
        case PROF_IFV:
            process("IFV", this->cycle_config.ifv_cycle_counter,
                    this->cycle_config.ifv_pull_every_n_cycles,
                    [&]()
                    { return this->pull_missing_internal_firmware_version_for_all_nodes(nodes_info); });
            process("IFV", this->cycle_config.ifv_cycle_counter,
                    this->cycle_config.ifv_pull_every_n_cycles,
                    [&]()
                    { return this->pull_missing_meter_firmware_version_for_all_nodes(nodes_info); });

            break;
        case PROF_NP:
            process("NP", this->cycle_config.nameplate_cycle_counter,
                    this->cycle_config.nameplate_pull_every_n_cycles,
                    [&]()
                    { return this->pull_missing_nameplate_for_all_nodes(nodes_info); });
            break;
        default:
            this->print_and_log("Unknown pull sequence token: %s (ignored)\n", token.c_str());
            break;
        }
    }

    // ─────────────────────────────────────────────────────────────────────────
    // 3. Save updated counters to database for persistence
    // ─────────────────────────────────────────────────────────────────────────
    if (MySqlDatabase::save_cycle_counters_to_db(this->gateway_id, this->cycle_config) != SUCCESS)
    {
        this->print_and_log("Failed to save cycle counters to DB\n");
        // Not fatal – continue
    }
    else
    {
        this->print_and_log("Cycle counters saved successfully\n");
    }

    this->print_and_log("%s completed successfully\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::IDLE;
    return SUCCESS;
}

ProfileType Client::getProfileType(const std::string &token)
{
    if (token == "IP")
        return PROF_IP;
    if (token == "BHP")
        return PROF_BHP;
    if (token == "DLP")
        return PROF_DLP;
    if (token == "BLP")
        return PROF_BLP;
    if (token == "TP")
        return PROF_TP;
    if (token == "SP")
        return PROF_SP;
    if (token == "IFV")
        return PROF_IFV;
    if (token == "NP")
        return PROF_NP;
    return PROF_NONE;
}

int Client::try_paths_for_profile_pull(
    NodeInfo &node, std::vector<uint8_t> (Client::*frame_fn)(uint8_t),
    uint8_t &page_index, const char *profile_name)
{
    this->print_and_log("Trying primary path for %s\n", profile_name);

    // ---------- PRIMARY PATH ----------
    this->tx_page_index_pull = 0;
    int ret =
        pull_profile_pages_on_path(node.primary_path, frame_fn, page_index, node);

    switch (ret)
    {
    case SUCCESS:
        this->print_and_log("%s pull successful on primary path\n", profile_name);
        return SUCCESS;

    case DLMS_ERROR:
        this->print_and_log("%s pull failed: DLMS_ERROR\n", profile_name);
        return DLMS_ERROR;

    case DLMS_CONNECTION_FAILED:
        this->print_and_log("%s pull failed on primary: DLMS connection failed\n",
                            profile_name);
        return DLMS_ERROR;

    case EXIT_LOOP:
        this->print_and_log(
            "Exit loop safety break reached for %s on primary path\n",
            profile_name);
        return EXIT_LOOP;

    default:
        this->print_and_log("Primary path failed for %s, checking alternates\n",
                            profile_name);
        break;
    }

    // ---------- ALTERNATE PATHS ----------
    if (this->gatewayStatus == Status::CONNECTED)
    {
        for (auto it = node.alternate_paths.begin();
             it != node.alternate_paths.end(); ++it)
        {
            const PathInfo &alt_path = *it;

            this->print_and_log("Trying alternate path (hop_count=%d) for %s\n",
                                alt_path.hop_count, profile_name);

            ret = pull_profile_pages_on_path(alt_path, frame_fn, page_index, node);

            switch (ret)
            {
            case SUCCESS:
            {
                this->print_and_log("%s pull successful using alternate path\n",
                                    profile_name);

                // Promote alternate → primary
                PathInfo old_primary = node.primary_path;
                node.primary_path = alt_path;

                node.alternate_paths.erase(it);
                node.alternate_paths.push_back(old_primary);

                return SUCCESS;
            }

            case DLMS_ERROR:
                this->print_and_log("%s pull failed: DLMS_ERROR\n", profile_name);
                return DLMS_ERROR;

            case DLMS_CONNECTION_FAILED:
                this->print_and_log(
                    "Alternate path failed for %s: DLMS connection issue\n",
                    profile_name);
                return DLMS_ERROR;

            case EXIT_LOOP:
                this->print_and_log(
                    "Exit loop safety break reached for %s on alternate path\n",
                    profile_name);
                return EXIT_LOOP;

            default:
                this->print_and_log("Alternate path failed for %s, trying next\n",
                                    profile_name);
                break;
            }
        }
    }

    this->print_and_log("All paths failed for %s\n", profile_name);
    return FAILURE;
}

int Client::pull_profile_pages_on_path(
    const PathInfo &path, std::vector<uint8_t> (Client::*frame_fn)(uint8_t),
    uint8_t &page_index, NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    uint8_t exit_loop_counter = 0;

    while (true)
    {
        if (exit_loop_counter++ >= 16)
        {
            this->print_and_log("Safety break: exit_loop_counter exceeded limit\n");
            return EXIT_LOOP;
        }

        this->print_and_log(
            "Requesting page %u on path (hop_count=%d) and exit_loop_counter: %u\n",
            page_index, path.hop_count, exit_loop_counter);

        std::vector<uint8_t> dlms_cmd = (this->*frame_fn)(page_index);

        if ((this->stateInfo.currentState == ClientCurrentState::VOLTAGE_EVENT || this->stateInfo.currentState == ClientCurrentState::CURRENT_EVENT || this->stateInfo.currentState == ClientCurrentState::POWER_EVENT || this->stateInfo.currentState == ClientCurrentState::TRANSACTION_EVENT || this->stateInfo.currentState == ClientCurrentState::OTHER_EVENT || this->stateInfo.currentState == ClientCurrentState::NON_ROLL_OVER_EVENT || this->stateInfo.currentState == ClientCurrentState::CONTROL_EVENT || this->stateInfo.currentState == ClientCurrentState::BILLING_HISTORY) && page_index > 0)
        {
            dlms_cmd = update_dlms_packet_for_page(dlms_cmd, page_index);
        }

        int ret = this->transmit_command_on_path_pmesh(MESH_DATA_QUERY, dlms_cmd,
                                                       path, 3);

        switch (ret)
        {
        case NEXT_PAGE_PRESENT:
        {
            this->print_and_log("Page %u received successfully, next page available. "
                                "Incrementing to page %u\n",
                                page_index, page_index + 1);
            page_index++;

            if (page_index >= 16)
            {
                this->print_and_log(
                    "Safety break reached: page_index=%u exceeds limit.\n", page_index);
                return FAILURE;
            }
            continue;
        }

        case SUCCESS:
        {
            this->print_and_log("Final page %u received successfully\n", page_index);
            return SUCCESS;
        }

        case DLMS_CONNECTION_FAILED:
        {
            this->print_and_log(
                "DLMS connection failed while reading. Attempting reconnection...\n");

            int rc = this->attempt_dlms_reconnect_all_paths(node, path);

            if (rc == SUCCESS)
            {
                this->print_and_log(
                    "DLMS reconnection successful. Retrying page %u...\n", page_index);
                continue;
            }

            this->print_and_log(
                "DLMS reconnection failed. Cannot continue reading page %u.\n",
                page_index);
            return DLMS_CONNECTION_FAILED;
        }
        case PAGE_INDEX_MISMATCH:
        {
            this->print_and_log(
                "Received page index mismatch for page %u. Expected %u. Retrying...\n",
                page_index, this->tx_page_index_pull);
            int rc = this->attempt_to_free_the_rf_queue_all_path(node, path);

            if (rc == SUCCESS)
            {
                this->print_and_log(
                    "Free RF Queue successful. Retrying page %u...\n", page_index);
                continue;
            }
            if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
            {
                this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
                return FAILURE;
            }

            this->print_and_log(
                "Free RF Queue failed. Cannot continue reading page %u.\n",
                page_index);
            continue;
        }

        case DLMS_ERROR:
        {
            this->print_and_log(
                "Received DLMS_ERROR response on page %u. No data present.\n",
                page_index);
            return DLMS_ERROR;
        }

        default:
        {
            this->print_and_log(
                "Unexpected response %d received for page %u. Aborting.\n", ret,
                page_index);
            return FAILURE;
        }
        }
    }

    return FAILURE;
}
std::vector<uint8_t>
Client::update_dlms_packet_for_page(
    const std::vector<uint8_t> &input,
    uint8_t page_index)
{
    if (input.size() < 7)
    {
        this->print_and_log("Invalid DLMS packet size\n");
        return {};
    }

    std::vector<uint8_t> packet;
    packet.assign(input.begin(), input.begin() + 7);

    packet[2] = page_index;

    // Example length update: adjust if your protocol uses a different rule
    packet[1] = static_cast<uint8_t>(packet.size());

    // Calculate checksum over bytes except checksum itself
    uint8_t checksum = 0;
    for (size_t i = 0; i < packet.size(); ++i)
    {
        checksum += packet[i];
    }

    packet.push_back(checksum);

    return packet;
}

int Client::transmit_command_on_path_pmesh(uint8_t packet_type,
                                           const std::vector<uint8_t> &cmd,
                                           PathInfo const &path,
                                           int timeout_retries)
{
    // this->print_and_log("%s start\n", __FUNCTION__);
    // std::vector<uint8_t> packet = this->frame_pmesh_command_packet(packet_type,
    // path, cmd); return this->transmit_command_and_validate_response(packet,
    // timeout_retries);

    try
    {
        this->print_and_log("%s start\n", __FUNCTION__);
        std::vector<uint8_t> packet =
            this->frame_pmesh_command_packet(packet_type, path, cmd);

        return this->transmit_command_and_validate_response(packet,
                                                            timeout_retries);
    }
    catch (const std::exception &e)
    {
        this->print_and_log("Unhandled exception: %s\n", e.what());
        return FAILURE;
    }
    catch (...)
    {
        this->print_and_log("Unknown unhandled exception\n");
        return FAILURE;
    }
}

int Client::unsilence_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto it = nodes_info.begin(); it != nodes_info.end(); ++it)
    {
        auto &mac = it->first;
        auto &node = it->second;

        this->print_and_log("Processing unsilence for node: ");
        this->print_data_in_hex(mac.data(), 8);

        if (node.missing_info.is_silenced == true)
        {
            int fuota_status = this->check_fuota_status(node);
            if (fuota_status == SUCCESS)
            {
                this->delete_node_from_unsilence_nodes_from_fuota(mac,
                                                                  this->gateway_id);
            }
            else if (fuota_status == ENABLED)
            {
                int result = this->fuota_disable_for_a_node(node);
                if (result == SUCCESS)
                {
                    this->print_and_log("Unsilence command success -> updating DB\n");
                    this->delete_node_from_unsilence_nodes_from_fuota(mac,
                                                                      this->gateway_id);
                }
                else
                {
                    this->print_and_log("Unsilence command failed -> not updating DB\n");
                }
            }
            else
            {
                this->print_and_log("Node FUOTA status unknown: %d\n", fuota_status);
            }
        }
        else
        {
            this->print_and_log("Node is not silenced. Skipping.\n");
        }

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
    }

    return SUCCESS;
}

int Client::check_fuota_status(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::FUOTA_STATUS;

    // ---------- PRIMARY PATH ----------
    {
        int ret = this->transmit_command_on_path_pmesh(
            MESH_COMMISSION_PACKET, this->fuota_status, node.primary_path, 3);
        if (ret != FAILURE)
        {
            this->print_and_log("Fuota status: %s\n",
                                (ret == 0) ? "DISABLED" : "ENABLED");
            return ret;
        }
        this->print_and_log("Primary path failed for node: ");
        this->print_data_in_hex(node.node_mac_address.data(), 8);
    }

    // ---------- ALTERNATE PATHS ----------
    if (this->gatewayStatus == Status::CONNECTED)
    {
        for (auto it = node.alternate_paths.begin();
             it != node.alternate_paths.end(); ++it)
        {
            PathInfo alt_path = *it;
            this->print_and_log("Trying alternate path (hop_count=%d)...\n",
                                alt_path.hop_count);

            int ret = this->transmit_command_on_path_pmesh(
                MESH_COMMISSION_PACKET, this->fuota_status, alt_path, 3);
            if (ret != FAILURE)
            {
                this->print_and_log("Fuota status (using alternate path): %s\n",
                                    (ret == 0) ? "DISABLED" : "ENABLED");
                this->print_and_log("Promoting alternate path to PRIMARY path\n");

                PathInfo old_primary = node.primary_path;
                node.primary_path = alt_path;
                node.alternate_paths.erase(it);
                node.alternate_paths.push_back(old_primary);

                return ret;
            }
        }
    }

    this->stateInfo.currentState = ClientCurrentState::IDLE;
    this->print_and_log("Fuota status read failed using all paths for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);
    return FAILURE;
}

int Client::fuota_disable_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::FUOTA_DISABLE;

    // ---------- PRIMARY PATH ----------
    {
        int ret = this->transmit_command_on_path_pmesh(
            MESH_COMMISSION_PACKET, this->fuota_disable, node.primary_path, 3);
        if (ret == SUCCESS)
        {
            this->print_and_log("Fuota disabled successful\n");
            return ret;
        }
        this->print_and_log("Primary path failed for node: ");
        this->print_data_in_hex(node.node_mac_address.data(), 8);
    }

    // ---------- ALTERNATE PATHS ----------
    if (this->gatewayStatus == Status::CONNECTED)
    {
        for (auto it = node.alternate_paths.begin();
             it != node.alternate_paths.end(); ++it)
        {
            PathInfo alt_path = *it;
            this->print_and_log("Trying alternate path (hop_count=%d)...\n",
                                alt_path.hop_count);

            int ret = this->transmit_command_on_path_pmesh(
                MESH_COMMISSION_PACKET, this->fuota_disable, alt_path, 3);
            if (ret != FAILURE)
            {

                this->print_and_log("Fuota disable (using alternate path)\n");
                this->print_and_log("Promoting alternate path to PRIMARY path\n");

                PathInfo old_primary = node.primary_path;
                node.primary_path = alt_path;
                node.alternate_paths.erase(it);
                node.alternate_paths.push_back(old_primary);

                return ret;
            }
        }
    }

    this->print_and_log("Fuota disable failed using all paths for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);
    return FAILURE;
}

int Client::attempt_dlms_reconnect(const PathInfo &path)
{
    this->print_and_log("Attempting DLMS reconnect on a new path...\n");

    auto old_state = this->stateInfo.currentState;
    this->stateInfo.currentState = ClientCurrentState::DLMS_CONNECT;

    int ret = this->transmit_command_on_path_pmesh(MESH_DATA_QUERY,
                                                   this->dlms_connect, path, 3);

    this->stateInfo.currentState = old_state;

    if (ret == DLMS_SUCCESS || ret == SUCCESS)
    {
        this->print_and_log("DLMS reconnect successful on new path.\n");
        return SUCCESS;
    }
    else if (ret == DLMS_CONNECTION_FAILED)
    {
        this->print_and_log("DLMS reconnect failed on new path.\n");
        return DLMS_CONNECTION_FAILED;
    }

    return FAILURE;
}

int Client::attempt_dlms_reconnect_all_paths(NodeInfo &node,
                                             const PathInfo &failed_path)
{
    // Try reconnect on failed path
    int ret = attempt_dlms_reconnect(failed_path);
    if (ret == SUCCESS)
    {
        return SUCCESS;
    }
    else if (ret == DLMS_CONNECTION_FAILED)
    {
        return DLMS_CONNECTION_FAILED;
    }

#if 1

    // Try all alternates
    if (this->gatewayStatus == Status::CONNECTED)
    {
        this->print_and_log("Trying alternate paths for DLMS reconnect...\n");

        for (size_t i = 0; i < node.alternate_paths.size(); ++i)
        {
            PathInfo const &cand = node.alternate_paths[i];
            int ret = attempt_dlms_reconnect(cand);
            if (ret == SUCCESS)
            {
                PathInfo old_primary = std::move(node.primary_path);
                node.primary_path = cand; // copy or move if needed

                // remove the chosen candidate and push old_primary at front
                node.alternate_paths.erase(std::remove_if(node.alternate_paths.begin(),
                                                          node.alternate_paths.end(),
                                                          [&](PathInfo const &p)
                                                          {
                                                              return p.hop_count ==
                                                                         cand.hop_count &&
                                                                     p.path == cand.path;
                                                          }),
                                           node.alternate_paths.end());
                node.alternate_paths.insert(node.alternate_paths.begin(),
                                            std::move(old_primary));
                return SUCCESS;
            }
            else if (ret == DLMS_CONNECTION_FAILED)
            {
                return DLMS_CONNECTION_FAILED; // or continue to try others if preferred
            }
        }
    }
#endif

    return FAILURE;
}

int Client::attempt_to_free_the_rf_queue_all_path(NodeInfo &node,
                                                  const PathInfo &path)
{
    auto old_state = this->stateInfo.currentState;
    this->stateInfo.currentState = ClientCurrentState::FREE_RF_QUEUE;
    // Try reconnect on failed path
    int ret = attempt_to_free_rf_queue(path);

    this->stateInfo.currentState = old_state;

    if (ret == SUCCESS)
    {
        return SUCCESS;
    }
    else if (ret == FAILURE)
    {
        return FAILURE;
    }

    return FAILURE;
}

int Client::attempt_to_free_rf_queue(const PathInfo &path)
{
    this->print_and_log("Attempting to free RF queue on a new path...\n");

    int loop_counter = 0;

    while (loop_counter++ < 3)
    {
        this->print_and_log("Free RF queue attempt %u on path (hop_count=%d)\n",
                            loop_counter, path.hop_count);

        int ret = this->transmit_command_on_path_pmesh(MESH_COMMISSION_PACKET, this->free_rf_queue, path, 3);

        if (ret == SUCCESS)
        {
            this->print_and_log("free RF queue successful on new path.\n");

            return SUCCESS;
        }
        else if (ret == FAILURE)
        {
            this->print_and_log("free RF queue failed on new path.\n");

            return FAILURE;
        }
        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected during free RF queue attempt.\n");

            return FAILURE;
        }
    }

    return FAILURE;
}

int Client::pull_internal_firmware_version_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::INTERNAL_FV;
    this->currentNode = &node;
    memset(node.profile_data.internal_firmware_version, 0,
           sizeof(node.profile_data.internal_firmware_version));

    // ---------- PRIMARY PATH ----------
    {
        int ret = this->transmit_command_on_path_pmesh(
            MESH_COMMISSION_PACKET, this->internal_firmware_version,
            node.primary_path, 3);
        if (ret == SUCCESS)
        {
            this->print_and_log("Internal firmware version success\n");
            this->currentNode = nullptr;
            return ret;
        }
        this->print_and_log("Primary path failed for node: ");
        this->print_data_in_hex(node.node_mac_address.data(), 8);
    }

    // ---------- ALTERNATE PATHS ----------
    if (this->gatewayStatus == Status::CONNECTED)
    {
        for (auto it = node.alternate_paths.begin();
             it != node.alternate_paths.end(); ++it)
        {
            PathInfo alt_path = *it;
            this->print_and_log("Trying alternate path (hop_count=%d)...\n",
                                alt_path.hop_count);

            int ret = this->transmit_command_on_path_pmesh(
                MESH_COMMISSION_PACKET, this->internal_firmware_version, alt_path, 3);
            if (ret == SUCCESS)
            {
                this->print_and_log("Internal firmware version success\n");
                this->print_and_log("Promoting alternate path to PRIMARY path\n");

                PathInfo old_primary = node.primary_path;
                node.primary_path = alt_path;
                node.alternate_paths.erase(it);
                node.alternate_paths.push_back(old_primary);

                this->currentNode = nullptr;
                return ret;
            }
        }
    }

    this->print_and_log(
        "Internal firmware version failed using all paths for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);

    this->stateInfo.currentState = ClientCurrentState::IDLE;
    this->currentNode = nullptr;
    return FAILURE;
}

int Client::pull_meter_firmware_version_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::METER_FIRMWARE_VERSION;
    this->currentNode = &node;
    memset(node.profile_data.meter_firmware_version, 0,
           sizeof(node.profile_data.meter_firmware_version));

    // ---------- PRIMARY PATH ----------
    {
        int ret = this->transmit_command_on_path_pmesh(
            MESH_DATA_QUERY, this->meter_firmware_version,
            node.primary_path, 3);
        if (ret == SUCCESS)
        {
            this->print_and_log("Internal firmware version success\n");
            this->currentNode = nullptr;
            return ret;
        }
        this->print_and_log("Primary path failed for node: ");
        this->print_data_in_hex(node.node_mac_address.data(), 8);
    }

    // ---------- ALTERNATE PATHS ----------
    if (this->gatewayStatus == Status::CONNECTED)
    {
        for (auto it = node.alternate_paths.begin();
             it != node.alternate_paths.end(); ++it)
        {
            PathInfo alt_path = *it;
            this->print_and_log("Trying alternate path (hop_count=%d)...\n",
                                alt_path.hop_count);

            int ret = this->transmit_command_on_path_pmesh(
                MESH_DATA_QUERY, this->meter_firmware_version, alt_path, 3);
            if (ret == SUCCESS)
            {
                this->print_and_log("meter firmware version success\n");
                this->print_and_log("Promoting alternate path to PRIMARY path\n");

                PathInfo old_primary = node.primary_path;
                node.primary_path = alt_path;
                node.alternate_paths.erase(it);
                node.alternate_paths.push_back(old_primary);

                this->currentNode = nullptr;
                return ret;
            }
        }
    }

    this->print_and_log(
        "Meter firmware version failed using all paths for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);

    this->stateInfo.currentState = ClientCurrentState::IDLE;
    this->currentNode = nullptr;
    return FAILURE;
}

int Client::pull_missing_internal_firmware_version_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto it = nodes_info.begin(); it != nodes_info.end(); ++it)
    {
        auto &mac = it->first;
        auto &node = it->second;

        this->print_and_log("Processing internal firmware version for node: ");
        this->print_data_in_hex(mac.data(), 8);

        if (node.missing_info.verify_ifv_presence == 0)
        {
            int result = this->pull_internal_firmware_version_for_a_node(node);

            if (result == SUCCESS)
            {
                this->print_and_log(
                    "Internal firmware version read success -> updating DB\n");
                this->update_internal_firmware_version_in_meter_details(
                    mac, this->gateway_id, node.profile_data.internal_firmware_version);
            }
            else
            {
                this->print_and_log(
                    "Internal firmware version read failed -> not updating DB\n");
            }
        }
        else
        {
            this->print_and_log(
                "Internal firmware version already present. Skipping.\n");
        }

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
    }

    return SUCCESS;
}

int Client::pull_missing_meter_firmware_version_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto it = nodes_info.begin(); it != nodes_info.end(); ++it)
    {
        auto &mac = it->first;
        auto &node = it->second;

        this->print_and_log("Processing meter firmware version for node: ");
        this->print_data_in_hex(mac.data(), 8);

        if (node.missing_info.verify_meter_firmware_version == 1)
        {
            int result = this->pull_meter_firmware_version_for_a_node(node);

            if (result == SUCCESS)
            {
                this->print_and_log(
                    "Meter firmware version read success -> updating DB\n");
                this->update_meter_firmware_version_in_meter_details(
                    mac, this->gateway_id, node.profile_data.meter_firmware_version);
            }
            else
            {
                this->print_and_log(
                    "Meter firmware version read failed -> not updating DB\n");
            }
        }
        else
        {
            this->print_and_log(
                "Meter firmware version already present. Skipping.\n");
        }

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
    }

    return SUCCESS;
}

int Client::pull_nameplate_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::NAMEPLATE;
    this->currentNode = &node;
    node.profile_data.name_plate_profile.clear();

    uint8_t page_index = 0;

    int ret = try_paths_for_profile_pull(
        node, &Client::frame_dlms_nameplate_command_packet, page_index,
        "Nameplate");

    this->currentNode = nullptr;
    return ret;
}

int Client::pull_missing_nameplate_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto it = nodes_info.begin(); it != nodes_info.end(); ++it)
    {
        auto &mac = it->first;
        auto &node = it->second;

        this->print_and_log("Processing nameplate for node: ");
        this->print_data_in_hex(mac.data(), 8);

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }

        if (node.missing_info.is_name_plate_available != true)
        {
            size_t path_bytes = node.primary_path.path.size();
            size_t ascii_hex_len = path_bytes * 2;

            std::vector<uint8_t> path_ascii(ascii_hex_len + 1, 0);
            Utility::convert_bytes_to_asc_hex_string(
                path_ascii.data(),
                node.primary_path.path.data(),
                path_bytes);

            std::string safe_path(reinterpret_cast<const char *>(path_ascii.data()),
                                  ascii_hex_len);

            // ── Build null-terminated MAC hex string for DB calls ─────────
            char new_mac[17] = {0};
            Utility::convert_bytes_to_asc_hex_string(
                (uint8_t *)new_mac,
                node.node_mac_address.data(),
                8);

            // ── Overwrite target_mac_address for this node ────────────────
            // target_mac_address is a class member (char[17]) shared across
            // calls; must be refreshed per node so pull_parameter_config and
            // insert_update_dlms_parameter_config operate on the correct meter.
            memset(this->target_mac_address, 0, sizeof(this->target_mac_address));
            memcpy(this->target_mac_address, new_mac, sizeof(new_mac)); // 17 bytes incl. '\0'

            // ── Step 1: Check if dlms_parameter_config is present in DB ──
            if (!if_parameter_config(new_mac))
            {
                this->print_and_log("dlms_parameter_config missing for (%s) — pulling...\n",
                                    new_mac);

                this->stateInfo.currentState = ClientCurrentState::PARAM_CONFIG_READ;
                int param_ret = this->pull_parameter_config_for_a_meter(
                    (uint8_t *)safe_path.c_str(),
                    node.primary_path.hop_count);

                if (param_ret != SUCCESS)
                {
                    this->print_and_log("dlms_parameter_config pull failed for (%s)\n",
                                        new_mac);
                    if (this->gatewayStatus == Status::DISCONNECTED)
                    {
                        this->print_and_log("Gateway disconnected during param config pull\n");
                        return FAILURE;
                    }
                    continue;
                }
            }
            else
            {
                this->print_and_log("dlms_parameter_config already present for (%s)\n",
                                    new_mac);
            }

            // ── Step 2: Fetch config byte ─────────────────────────────────
            int config = fetch_parameter_config_status(new_mac);
            if (config == FAILURE)
            {
                this->print_and_log("fetch_parameter_config_status failed for (%s) — skipping NP pull\n",
                                    new_mac);
                continue;
            }

            this->dlms_parameter_config_data_available = static_cast<uint8_t>(config);
            this->print_and_log("dlms_parameter_config_data_available = 0x%02X for (%s)\n",
                                this->dlms_parameter_config_data_available, new_mac);

            if (this->pull_nameplate_for_a_node(node) == SUCCESS)
            {
                this->insert_name_plate_data(mac, this->gateway_id,
                                             &node.profile_data.name_plate_profile);
                this->dlms_parameter_config_data_available = 0;
                node.profile_data.name_plate_profile.clear();
            }
        }
        else
        {
            this->print_and_log("Nameplate already present. Skipping.\n");
        }

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
    }

    return SUCCESS;
}

int Client::pull_daily_load_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::DAILY_LOAD;
    this->currentNode = &node;
    node.profile_data.daily_load_profile.clear();

    uint8_t page_index = 0;

    int ret =
        try_paths_for_profile_pull(node, &Client::frame_dlms_dlp_command_packet,
                                   page_index, "Daily Load Profile");

    this->currentNode = nullptr;
    return ret;
}

int Client::pull_missing_daily_load_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto it = nodes_info.begin(); it != nodes_info.end(); ++it)
    {
        auto &mac = it->first;
        auto &node = it->second;

        this->print_and_log("Processing daily load profile for node: ");
        this->print_data_in_hex(mac.data(), 8);

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        if (node.missing_info.is_dlp_available != true)
        {
            auto res = this->pull_daily_load_profile_for_a_node(node);
            if (res == SUCCESS)
            {
                this->insert_daily_load_profile_data(
                    mac, this->gateway_id, node.profile_data.daily_load_profile, 0);
                node.profile_data.daily_load_profile.clear();
            }
            else if (res == DLMS_ERROR && Empty_object_flag)
            {

                this->print_and_log("DLMS_ERROR received, Inserting dlms error record to data base\n");
                this->insert_daily_load_profile_data_on_empty_object(
                    mac, this->gateway_id, node.profile_data.daily_load_profile, 1);
                Empty_object_flag = 0; // reset flag after handling
            }
        }
        else
        {
            this->print_and_log("Daily load profile already present. Skipping.\n");
        }

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
    }

    return SUCCESS;
}

int Client::pull_block_load_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::BLOCK_LOAD;
    this->currentNode = &node;
    node.profile_data.block_load_profile.clear();

    uint8_t page_index = 0;

    int ret =
        try_paths_for_profile_pull(node, &Client::frame_dlms_blp_command_packet,
                                   page_index, "Block Load Profile");

    this->currentNode = nullptr;
    return ret;
}

int Client::pull_missing_block_load_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto it = nodes_info.begin(); it != nodes_info.end(); ++it)
    {
        auto &mac = it->first;
        auto &node = it->second;

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        this->print_and_log("Processing block load profile for node: ");
        this->print_data_in_hex(mac.data(), 8);

        if (node.missing_info.is_blp_available != true)
        {
            if (this->pull_block_load_profile_for_a_node(node) == SUCCESS)
            {
                int cycle_id = this->calculate_cycle_id_for_block_load();
                this->insert_block_load_profile_data(
                    mac, this->gateway_id, cycle_id,
                    node.profile_data.block_load_profile, 0);
                node.profile_data.block_load_profile.clear();
            }
        }
        else
        {
            this->print_and_log("Block load profile already present. Skipping.\n");
        }

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
    }

    return SUCCESS;
}

int Client::pull_billing_history_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    this->stateInfo.currentState = ClientCurrentState::BILLING_HISTORY;
    this->currentNode = &node;
    node.profile_data.billing_history.clear();

    uint8_t page_index = 0;

    // ── Fetch current_entries from DB ─────────────────────────────────────
    // ── Convert binary MAC → ASCII hex string ────────────────────────────
    char mac_hex[17] = {0};
    Utility::convert_bytes_to_asc_hex_string(
        (uint8_t *)mac_hex,
        this->currentNode->node_mac_address.data(),
        8); // 8 binary bytes → 16 ASCII hex chars

    int db_ret = fetch_billing_current_entries(
        mac_hex, // ✅ "A353558700000044" — safe for SQL
        this->gateway_id,
        this->current_entries);

    if (db_ret != SUCCESS)
    {
        this->print_and_log("%s: no billing records for mac=%s — returning empty\n",
                            __FUNCTION__, mac_hex);
        return FAILURE;
    }

    this->print_and_log("%s: current_entries=%u for mac=%s\n",
                        __FUNCTION__, this->current_entries, mac_hex);

    int ret =
        try_paths_for_profile_pull(node, &Client::frame_dlms_bhp_command_packet,
                                   page_index, "Billing History Profile");

    this->currentNode = nullptr;
    return ret;
}

int Client::pull_missing_billing_history_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto it = nodes_info.begin(); it != nodes_info.end(); ++it)
    {
        auto &mac = it->first;
        auto &node = it->second;
        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        this->print_and_log("Processing billing history profile for node: ");
        this->print_data_in_hex(mac.data(), 8);

        if (node.missing_info.is_bhp_available != true)
        {
            if (this->pull_billing_history_profile_for_a_node(node) == SUCCESS)
            {
                this->insert_billing_history_profile_data(
                    mac, this->gateway_id, node.profile_data.billing_history, 0);
                node.profile_data.billing_history.clear();
            }
        }
        else
        {
            this->print_and_log(
                "Billing history profile already present. Skipping.\n");
        }

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
    }

    return SUCCESS;
}

int Client::pull_missing_events_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    if (this->pull_all_tamper_event_profile_for_all_nodes(nodes_info) != SUCCESS)
    {
        this->print_and_log("Pull tamper event profile failed\n");
        return FAILURE;
    }

    return SUCCESS;
}

int Client::pull_all_tamper_event_profile_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto it = nodes_info.begin(); it != nodes_info.end(); ++it)
    {
        auto &mac = it->first;
        auto &node = it->second;

        this->init_tamper_parameters(node);

        this->print_and_log("Processing tamper profile for node: ");
        this->print_data_in_hex(mac.data(), 8);
        if (this->pull_all_tamper_event_profile_for_a_node(node) != SUCCESS)
        {
            this->print_and_log("Pull all tamper event profile failed\n");
            if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
            {
                this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
                this->need_to_validate_src_addr = false;
                return FAILURE;
            }
            continue; // move to next node even if this one fails
        }

        set_recv_timeout_for_client(DLMS_PROFILE_TIMEOUT);

        // this->process_AllEvents_case(5);
        clear_profile_for_type(5);

        char mac_hex[17] = {0};

        PullData::mac_to_hex(mac, mac_hex);

        if (fetch_latest_dlms_all_tamper(mac_hex, this->gateway_id, *this) != true)
        {
            this->print_and_log("Failed to fetch latest tamper event record from DB\n");

            continue; // move to next node even if this one fails
        }

        for (uint8_t event_index = 0; event_index <= 6; ++event_index)
        {
            switch (event_index)
            {
            case 0:
                if (this->pull_voltage_event_profile_for_a_node(node) == SUCCESS)
                    this->print_and_log("Voltage event profile pull success\n");
                break;

            case 1:
                if (this->pull_current_event_profile_for_a_node(node) == SUCCESS)
                    this->print_and_log("Current event profile pull success\n");
                break;

            case 2:
                if (this->pull_power_event_profile_for_a_node(node) == SUCCESS)
                    this->print_and_log("Power event profile pull success\n");
                break;

            case 3:
                if (this->pull_transaction_event_profile_for_a_node(node) == SUCCESS)
                    this->print_and_log("Transaction event profile pull success\n");
                break;

            case 4:
                if (this->pull_non_rollover_event_profile_for_a_node(node) == SUCCESS)
                    this->print_and_log("Non-rollover event profile pull success\n");
                break;

            case 5:
                if (this->pull_other_event_profile_for_a_node(node) == SUCCESS)
                    this->print_and_log("Other event profile pull success\n");
                break;

            case 6:
                if (this->pull_control_event_profile_for_a_node(node) == SUCCESS)
                    this->print_and_log("Control event profile pull success\n");
                break;
            }
        }

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            this->need_to_validate_src_addr = false;
            return FAILURE;
        }
    }
    this->need_to_validate_src_addr = false;
    return SUCCESS;
}

int Client::pull_all_tamper_event_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // --- Global precondition check ---
    if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
        FUOTA_flag == 1 || Meter_Fuota_flag == 1)
    {
        this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
        return FAILURE;
    }

    this->stateInfo.currentState = ClientCurrentState::ALL_TAMPER_DATA;
    this->currentNode = &node;
    node.profile_data.events.clear();
    set_recv_timeout_for_client(DLMS_PROFILE_TIMEOUT);

    // List of all tamper states in the order they are processed
    // Note: all_tamper_state is uint8_t, so we store the enum values as uint8_t.
    const uint8_t states[] = {
        static_cast<uint8_t>(ClientAllTamperState::VOLTAGE),
        static_cast<uint8_t>(ClientAllTamperState::CURRENT),
        static_cast<uint8_t>(ClientAllTamperState::POWER),
        static_cast<uint8_t>(ClientAllTamperState::TRANSACTION),
        static_cast<uint8_t>(ClientAllTamperState::OTHER),
        static_cast<uint8_t>(ClientAllTamperState::NON_ROLLOVER),
        static_cast<uint8_t>(ClientAllTamperState::CONTROL)};
    const int num_states = sizeof(states) / sizeof(states[0]);

    int ret = SUCCESS; // holds the last return value

    for (int i = 0; i < num_states; ++i)
    {
        // Set the current tamper state (cast to uint8_t as required)
        this->all_tamper_state = states[i];

        // Re‑check the global condition before each call
        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set during tamper pull. Exiting.\n");
            ret = FAILURE;
            break;
        }

        uint8_t page_index = 0; // each state starts from page 0

        int call_ret = try_paths_for_profile_pull(
            node,
            &Client::frame_dlms_all_tamper_event_command_packet,
            page_index,
            "All Tamper Event Profile");

        // Record the result (overwrites previous, as in original)
        if (call_ret != SUCCESS)
        {
            ret = call_ret;
        }
    }

    // Clean up
    this->currentNode = nullptr;
    this->all_tamper_state = static_cast<uint8_t>(ClientAllTamperState::IDLE);
    this->stateInfo.currentState = ClientCurrentState::IDLE;
    return ret;
}
int Client::init_tamper_parameters(NodeInfo &node)
{
    this->DB_parameter.req_id = 0;
    this->DB_parameter.gateway_id = this->gateway_id;

    // Convert full MAC address to hex string (8 bytes = 16 hex chars + null terminator)
    uint8_t mac_hex_buffer[17] = {0};
    Utility::convert_bytes_to_asc_hex_string(mac_hex_buffer, node.node_mac_address.data(), 8);
    this->DB_parameter.meter_mac_address = std::string((char *)mac_hex_buffer);

    // Convert serial number (last 4 bytes of MAC) to hex string (4 bytes = 8 hex chars + null terminator)
    uint8_t serial_hex_buffer[9] = {0};
    Utility::convert_bytes_to_asc_hex_string(serial_hex_buffer, node.node_mac_address.data() + 4, 4);
    this->DB_parameter.meter_serial_no = std::string((char *)serial_hex_buffer);

    this->DB_parameter.command = 0;
    this->DB_parameter.status = 0;
    this->DB_parameter.push_alaram = 0;

    return 0;
}

int Client::pull_voltage_event_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::VOLTAGE_EVENT;
    this->currentNode = &node;
    node.profile_data.events.clear();

    int event_index = 0; //  voltage event is at index 0, adjust if needed

    uint8_t total_records = this->current_record_count[0];
    if (total_records == 0)
    {
        this->print_and_log("No records for event index %u\n", event_index);
        return SUCCESS;
    }

    uint8_t remaining = 0;

    int ret = SUCCESS;
    this->start_record_index = 0;
    this->num_of_records = 0;
    this->tamper_download_type = 6; // voltage event profile, adjust if needed

    // function to check number of records present in DB for the node and event type and pull for remaining records if DB has some records for the event type
    char buf[] = "voltage_tamper_data";
    char mac_hex[17] = {0};
    PullData::mac_to_hex(node.node_mac_address, mac_hex);

    int current_count = this->count_rows_for_profile(buf, mac_hex, this->gateway_id);
    this->print_and_log("Total records: %u, Current count in DB: %d\n", total_records, current_count);
    remaining = (total_records > current_count) ? (total_records - current_count) : 0;

    uint8_t start_record = (current_count > 0) ? current_count + 1 : 1;

    while (remaining > 0)
    {
        uint8_t record_count = (remaining > 10) ? 10 : static_cast<uint8_t>(remaining);

        this->start_record_index = start_record;
        this->num_of_records = record_count;
        uint8_t page_index = 0;

        ret = try_paths_for_profile_pull(
            node, &Client::frame_dlms_voltage_event_command_packet, page_index,
            "Voltage Event Profile");

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        if (ret != SUCCESS)
        {
            this->print_and_log("Failed to pull voltage event profile for node: ");
            this->print_data_in_hex(node.node_mac_address.data(), 8);
            return FAILURE;
        }

        remaining -= record_count;
        start_record += record_count;
    }
    this->print_and_log("Completed pulling voltage event profile for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);

    this->stateInfo.currentState = ClientCurrentState::IDLE;
    this->currentNode = nullptr;
    return ret;
}

int Client::pull_current_event_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::CURRENT_EVENT;
    this->currentNode = &node;
    node.profile_data.events.clear();

    int event_index = 1; //  current event is at index 1, adjust if needed

    uint16_t total_records = this->current_record_count[event_index];
    if (total_records == 0)
    {
        this->print_and_log("No records for event index %u\n", event_index);
        return SUCCESS;
    }

    uint16_t remaining = 0;
    int ret = SUCCESS;
    this->start_record_index = 0;
    this->num_of_records = 0;
    this->tamper_download_type = 7; // current event profile, adjust if needed

    // function to check number of records present in DB for the node and event type and pull for remaining records if DB has some records for the event type
    char buf[] = "current_tamper_data";
    char mac_hex[17] = {0};
    PullData::mac_to_hex(node.node_mac_address, mac_hex);

    int current_count = this->count_rows_for_profile(buf, mac_hex, this->gateway_id);
    this->print_and_log("Total records: %u, Current count in DB: %d\n", total_records, current_count);
    remaining = (total_records > current_count) ? (total_records - current_count) : 0;
    uint8_t start_record = (current_count > 0) ? current_count + 1 : 1;

    while (remaining > 0)
    {
        uint8_t record_count = (remaining > 10) ? 10 : static_cast<uint8_t>(remaining);

        this->start_record_index = start_record;
        this->num_of_records = record_count;
        uint8_t page_index = 0;

        ret = try_paths_for_profile_pull(
            node, &Client::frame_dlms_current_event_command_packet, page_index,
            "Current Event Profile");

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        if (ret != SUCCESS)
        {
            this->print_and_log("Failed to pull current event profile for node: ");
            this->print_data_in_hex(node.node_mac_address.data(), 8);
            return FAILURE;
        }

        remaining -= record_count;
        start_record += record_count;
    }
    this->print_and_log("Completed pulling current event profile for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);
    this->stateInfo.currentState = ClientCurrentState::IDLE;
    this->currentNode = nullptr;
    return ret;
}

int Client::pull_power_event_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::POWER_EVENT;
    this->currentNode = &node;
    node.profile_data.events.clear();

    int event_index = 2; //  power event is at index 2, adjust if needed

    uint16_t total_records = this->current_record_count[event_index];
    if (total_records == 0)
    {
        this->print_and_log("No records for event index %u\n", event_index);
        return SUCCESS;
    }

    uint16_t remaining = 0;
    int ret = SUCCESS;
    this->start_record_index = 0;
    this->num_of_records = 0;
    this->tamper_download_type = 8; // power event profile, adjust if needed
    // function to check number of records present in DB for the node and event type and pull for remaining records if DB has some records for the event type
    char buf[] = "power_failure_tamper_data";
    char mac_hex[17] = {0};
    PullData::mac_to_hex(node.node_mac_address, mac_hex);

    int current_count = this->count_rows_for_profile(buf, mac_hex, this->gateway_id);
    this->print_and_log("Total records: %u, Current count in DB: %d\n", total_records, current_count);
    remaining = (total_records > current_count) ? (total_records - current_count) : 0;
    uint8_t start_record = (current_count > 0) ? current_count + 1 : 1;

    while (remaining > 0)
    {
        uint8_t record_count = (remaining > 10) ? 10 : static_cast<uint8_t>(remaining);

        this->start_record_index = start_record;
        this->num_of_records = record_count;
        uint8_t page_index = 0;

        ret = try_paths_for_profile_pull(
            node, &Client::frame_dlms_power_event_command_packet, page_index,
            "Power Event Profile");

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        if (ret != SUCCESS)
        {
            this->print_and_log("Failed to pull power event profile for node: ");
            this->print_data_in_hex(node.node_mac_address.data(), 8);
            return FAILURE;
        }

        remaining -= record_count;
        start_record += record_count;
    }
    this->print_and_log("Completed pulling Power event profile for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);
    this->stateInfo.currentState = ClientCurrentState::IDLE;
    this->currentNode = nullptr;
    return ret;
}

int Client::pull_transaction_event_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::TRANSACTION_EVENT;
    this->currentNode = &node;
    node.profile_data.events.clear();

    int event_index = 3; //  transactional event is at index 3, adjust if needed

    uint16_t total_records = this->current_record_count[event_index];
    if (total_records == 0)
    {
        this->print_and_log("No records for event index %u\n", event_index);
        return SUCCESS;
    }

    uint16_t remaining = 0;
    int ret = SUCCESS;
    this->start_record_index = 0;
    this->num_of_records = 0;
    this->tamper_download_type = 9; // transactional event profile, adjust if needed

    char buf[] = "transaction_tamper_data";
    char mac_hex[17] = {0};
    PullData::mac_to_hex(node.node_mac_address, mac_hex);

    int current_count = this->count_rows_for_profile(buf, mac_hex, this->gateway_id);
    this->print_and_log("Total records: %u, Current count in DB: %d\n", total_records, current_count);
    remaining = (total_records > current_count) ? (total_records - current_count) : 0;
    uint8_t start_record = (current_count > 0) ? current_count + 1 : 1;

    while (remaining > 0)
    {
        uint8_t record_count = (remaining > 10) ? 10 : static_cast<uint8_t>(remaining);

        this->start_record_index = start_record;
        this->num_of_records = record_count;
        uint8_t page_index = 0;

        ret = try_paths_for_profile_pull(
            node, &Client::frame_dlms_transaction_event_command_packet, page_index,
            "Transactional Event Profile");

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        if (ret != SUCCESS)
        {
            this->print_and_log("Failed to pull transaction event profile for node: ");
            this->print_data_in_hex(node.node_mac_address.data(), 8);
            return FAILURE;
        }

        remaining -= record_count;
        start_record += record_count;
    }
    this->print_and_log("Completed pulling Transaction event profile for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);
    this->stateInfo.currentState = ClientCurrentState::IDLE;
    this->currentNode = nullptr;
    return ret;
}

int Client::pull_other_event_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::OTHER_EVENT;
    this->currentNode = &node;
    node.profile_data.events.clear();

    int event_index = 5; //  OTHER event is at index 5, adjust if needed

    uint16_t total_records = this->current_record_count[event_index];
    if (total_records == 0)
    {
        this->print_and_log("No records for event index %u\n", event_index);
        return SUCCESS;
    }

    uint16_t remaining = 0;
    int ret = SUCCESS;
    this->start_record_index = 0;
    this->num_of_records = 0;
    this->tamper_download_type = 10; // other event profile, adjust if needed

    char buf[] = "other_utility_based_tamper_data";
    char mac_hex[17] = {0};
    PullData::mac_to_hex(node.node_mac_address, mac_hex);

    int current_count = this->count_rows_for_profile(buf, mac_hex, this->gateway_id);
    this->print_and_log("Total records: %u, Current count in DB: %d\n", total_records, current_count);
    remaining = (total_records > current_count) ? (total_records - current_count) : 0;
    uint8_t start_record = (current_count > 0) ? current_count + 1 : 1;

    while (remaining > 0)
    {
        uint8_t record_count = (remaining > 10) ? 10 : static_cast<uint8_t>(remaining);

        this->start_record_index = start_record;
        this->num_of_records = record_count;
        uint8_t page_index = 0;

        ret = try_paths_for_profile_pull(
            node, &Client::frame_dlms_other_event_command_packet, page_index,
            "Other Event Profile");

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        if (ret != SUCCESS)
        {
            this->print_and_log("Failed to pull voltage event profile for node: ");
            this->print_data_in_hex(node.node_mac_address.data(), 8);
            return FAILURE;
        }

        remaining -= record_count;
        start_record += record_count;
    }
    this->print_and_log("Completed pulling Other event profile for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);
    this->stateInfo.currentState = ClientCurrentState::IDLE;
    this->currentNode = nullptr;
    return ret;
}

int Client::pull_non_rollover_event_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::NON_ROLL_OVER_EVENT;
    this->currentNode = &node;
    node.profile_data.events.clear();

    int event_index = 4; //  non-rollover event is at index 4, adjust if needed

    uint16_t total_records = this->current_record_count[event_index];
    if (total_records == 0)
    {
        this->print_and_log("No records for event index %u\n", event_index);
        return SUCCESS;
    }

    uint16_t remaining = 0;
    int ret = SUCCESS;
    this->start_record_index = 0;
    this->num_of_records = 0;
    this->tamper_download_type = 11; // non-rollover event profile, adjust if needed

    char buf[] = "non_roll_over_tamper_data";
    char mac_hex[17] = {0};
    PullData::mac_to_hex(node.node_mac_address, mac_hex);

    int current_count = this->count_rows_for_profile(buf, mac_hex, this->gateway_id);
    this->print_and_log("Total records: %u, Current count in DB: %d\n", total_records, current_count);
    remaining = (total_records > current_count) ? (total_records - current_count) : 0;
    uint8_t start_record = (current_count > 0) ? current_count + 1 : 1;

    while (remaining > 0)
    {
        uint8_t record_count = (remaining > 10) ? 10 : static_cast<uint8_t>(remaining);

        this->start_record_index = start_record;
        this->num_of_records = record_count;
        uint8_t page_index = 0;

        ret = try_paths_for_profile_pull(
            node, &Client::frame_dlms_non_rollover_event_command_packet, page_index,
            "Non-Rollover Event Profile");

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        if (ret != SUCCESS)
        {
            this->print_and_log("Failed to pull non roll over event profile for node: ");
            this->print_data_in_hex(node.node_mac_address.data(), 8);
            return FAILURE;
        }

        remaining -= record_count;
        start_record += record_count;
    }

    this->print_and_log("Completed pulling non-rollover event profile for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);
    this->stateInfo.currentState = ClientCurrentState::IDLE;

    this->currentNode = nullptr;
    return ret;
}

int Client::pull_control_event_profile_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    this->stateInfo.currentState = ClientCurrentState::CONTROL_EVENT;
    this->currentNode = &node;
    node.profile_data.events.clear();

    int event_index = 6; //  control event is at index 6, adjust if needed

    uint8_t total_records = this->current_record_count[event_index];
    if (total_records == 0)
    {
        this->print_and_log("No records for event index %u\n", event_index);
        return SUCCESS;
    }

    int remaining = 0;
    int ret = SUCCESS;
    this->start_record_index = 0;
    this->num_of_records = 0;
    this->tamper_download_type = 12; // control event profile, adjust if needed

    char buf[] = "control_events_tamper_data";
    char mac_hex[17] = {0};
    PullData::mac_to_hex(node.node_mac_address, mac_hex);

    uint8_t current_count = this->count_rows_for_profile(buf, mac_hex, this->gateway_id);
    this->print_and_log("Total records: %u, Current count in DB: %d\n", total_records, current_count);
    remaining = (total_records > current_count) ? (total_records - current_count) : 0;
    uint8_t start_record = (current_count > 0) ? current_count + 1 : 1;

    while (remaining > 0)
    {
        uint8_t record_count = (remaining > 10) ? 10 : static_cast<uint8_t>(remaining);

        this->start_record_index = start_record;
        this->num_of_records = record_count;
        uint8_t page_index = 0;

        ret = try_paths_for_profile_pull(
            node, &Client::frame_dlms_control_event_command_packet, page_index,
            "Control Event Profile");

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        if (ret != SUCCESS)
        {
            this->print_and_log("Failed to pull control event profile for node: ");
            this->print_data_in_hex(node.node_mac_address.data(), 8);
            return FAILURE;
        }

        remaining -= record_count;
        start_record += record_count;
    }

    this->print_and_log("Completed pulling control event profile for node: ");
    this->print_data_in_hex(node.node_mac_address.data(), 8);
    this->stateInfo.currentState = ClientCurrentState::IDLE;

    this->currentNode = nullptr;
    return ret;
}

int Client::pull_instantaneous_profile_for_cycle(NodeInfo &node, int cycle)
{
    this->print_and_log("Pulling IP for cycle %d\n", cycle);

    this->stateInfo.currentState = ClientCurrentState::INSTANTANEOUS_PROFILE;
    this->currentNode = &node;
    this->current_ip_cycle = cycle;

    uint8_t page_index = 0;

    int ret =
        try_paths_for_profile_pull(node, &Client::frame_dlms_ip_command_packet,
                                   page_index, "Instantaneous Profile");

    this->current_ip_cycle = -1;
    this->currentNode = nullptr;
    return ret;
}

int Client::pull_missing_instantaneous_for_a_node(NodeInfo &node)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    auto &missing_cycles = node.missing_info.missing_ip_cycles;

    if (missing_cycles.empty())
    {
        this->print_and_log("List empty\n");
        return SUCCESS;
    }

    if (missing_cycles.size() > 4)
    {
        this->print_and_log("Max four cycles allowed\n");
        missing_cycles.resize(4);
    }

    for (auto it = missing_cycles.begin(); it != missing_cycles.end();)
    {
        int cycle = *it;

        int ret = this->pull_instantaneous_profile_for_cycle(node, cycle);
        if (ret == SUCCESS)
        {
            this->print_and_log("IP cycle %d downloaded successfully\n", cycle);
            int cycle_id = calculate_cycle_id(cycle);
            this->insert_instantaneous_parameters_profile_data(
                node.node_mac_address, this->gateway_id, cycle_id,
                node.profile_data.instantaneous_profile, 0);
            it = missing_cycles.erase(it); // remove downloaded cycle
        }
        else if (ret == DLMS_ERROR)
        {
            this->print_and_log("DLMS error on IP cycle %d, will retry later\n", cycle);
            it = missing_cycles.erase(it); // remove downloaded cycle
        }
        else if (ret == EXIT_LOOP)
        {
            this->print_and_log("Exit loop on IP cycle %d, will retry later\n", cycle);
            it = missing_cycles.erase(it); // remove downloaded cycle
        }
        else
        {
            this->print_and_log("Failed IP cycle %d\n", cycle);
            it = missing_cycles.erase(it); // remove downloaded cycle
            // return FAILURE; // stop on failure
        }
    }

    return SUCCESS;
}

int Client::pull_missing_ip_profile_for_all_nodes(
    std::map<std::array<uint8_t, 8>, NodeInfo> &nodes_info)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    for (auto &kv : nodes_info)
    {
        auto &mac = kv.first;
        NodeInfo &node = kv.second;

        this->print_and_log("Processing instantaneous profile for node: ");
        this->print_data_in_hex(mac.data(), 8);
        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
        if (!node.missing_info.missing_ip_cycles.empty())
        {
            if (this->pull_missing_instantaneous_for_a_node(node) == SUCCESS)
            {
                this->print_and_log("Pull missings cycles for a node is successful\n");
                node.profile_data.instantaneous_profile.clear();
            }
        }
        else
        {
            this->print_and_log(
                "No missing instantaneous profile cycles. Skipping.\n");
        }

        if (this->gatewayStatus == Status::DISCONNECTED || ODM_Flag == 1 ||
            FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("Gateway disconnected or ODM_Flag set. Exiting.\n");
            return FAILURE;
        }
    }

    return SUCCESS;
}

/* std::vector<uint8_t> Client::frame_pmesh_command_packet(uint8_t packet_type,
PathInfo const &path_info, const std::vector<uint8_t> &cmd)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::vector<uint8_t> packet;
    packet.resize(256);
    size_t pos = 0;

    auto push = [&](uint8_t value) {
        packet[pos++] = value;
    };

    auto push_mem = [&](const void *src, size_t len) {
        memcpy(&packet[pos], src, len);
        pos += len;
    };

    push(HES_START_BYTE);
    push(0x00); // placeholder for LENGTH
    push(packet_type);
    push_mem(&this->gateway_details.panid[0], 4);
    push_mem(&this->gateway_details.serial_number[4], 4);
    push(0x00);                // router_index
    push(path_info.hop_count); // hop count
    push_mem(path_info.path.data(), path_info.path.size());
    push_mem(cmd.data(), cmd.size());
    uint8_t total_len = static_cast<uint8_t>(pos); // pos = total bytes written
    packet[1] = total_len - 1;                     // Length exclude start byte
    packet.resize(pos);
    return packet;
} */

std::vector<uint8_t>
Client::frame_pmesh_command_packet(uint8_t packet_type,
                                   PathInfo const &path_info,
                                   const std::vector<uint8_t> &cmd)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // Build packet safely using push_back/insert to avoid out-of-bounds writes.
    std::vector<uint8_t> packet;
    packet.reserve(512);

    // Header
    packet.push_back(HES_START_BYTE);
    packet.push_back(0x00); // placeholder for LENGTH
    packet.push_back(packet_type);

    // PAN ID (4 bytes)
    packet.insert(packet.end(), this->gateway_details.panid.begin(),
                  this->gateway_details.panid.end());

    // Serial number (last 4 bytes)
    packet.insert(packet.end(), this->gateway_details.serial_number.begin() + 4,
                  this->gateway_details.serial_number.end());

    // Router index
    packet.push_back(0x00);

    // Hop count
    if (path_info.hop_count <= 8)
        packet.push_back(static_cast<uint8_t>(path_info.hop_count));
    else
    {
        this->print_and_log("Invalid hop count %d. Setting to 8.\n",
                            path_info.hop_count);
        throw std::out_of_range("Hop count exceeds maximum allowed value of 8");
    }

    // Path bytes (if any)
    if ((path_info.path.size() > 0 && path_info.path.size() < 128) &&
        !path_info.path.empty())
    {
        packet.insert(packet.end(), path_info.path.begin(), path_info.path.end());
    }
    else
    {
        this->print_and_log(
            "No path bytes to insert or invalid size (%zu). Skipping path bytes.\n",
            path_info.path.size());
        throw std::out_of_range("Path size invalid or empty");
    }

    // Command payload
    if (cmd.size() >= 64)
    {
        this->print_and_log(
            "Command size too large (%zu). Truncating to 64 bytes.\n", cmd.size());
        throw std::out_of_range(
            "Command size exceeds maximum allowed value of 64 bytes");
    }

    if (!cmd.empty())
    {
        packet.insert(packet.end(), cmd.begin(), cmd.end());
    }
    else
    {
        this->print_and_log(
            "No command bytes to insert. Skipping command payload.\n");
        throw std::out_of_range("Command payload is empty");
    }
    // Set length (exclude start byte)
    if (packet.size() >= 2)
        packet[1] = static_cast<uint8_t>(packet.size() - 1);

    return packet;
}

std::vector<uint8_t>
Client::frame_dlms_nameplate_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::vector<uint8_t> packet;
    packet.resize(8);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    { packet[pos++] = value; };

    push(ATCMD_START_BYTE); // Start byte
    push(0x07);             // Length
    push(page_index);       // Page index
    push(FI_INSTANT_DATA);  // Instant data
    push(0x00);             // Command
    push(0x00);             // Sub command
    push(0x00);             // Latest

    // Calculate checksum
    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
        checksum += packet[i];

    push(checksum); // Checksum

    return packet;
}

std::vector<uint8_t> Client::frame_dlms_ip_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    if (this->current_ip_cycle < 0 || this->current_ip_cycle > 3)
    {
        this->print_and_log("Invalid IP cycle %d (expected 0-3)\n",
                            this->current_ip_cycle);
    }

    std::vector<uint8_t> packet;
    packet.resize(8);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    { packet[pos++] = value; };

    push(ATCMD_START_BYTE);                             // Start byte
    push(0x07);                                         // Length
    push(page_index);                                   // Page index
    push(FI_CACHE_DATA);                                // Instant data
    push(COMMAND_IP_PROFILE);                           // Command
    push(0x00);                                         // Sub command
    push(static_cast<uint8_t>(this->current_ip_cycle)); // Latest

    // Calculate checksum
    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
        checksum += packet[i];

    push(checksum); // Checksum

    return packet;
}

std::vector<uint8_t> Client::frame_dlms_dlp_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    { packet[pos++] = value; };

    push(ATCMD_START_BYTE);           // Start byte
    push(0x00);                       // Length placeholder
    push(page_index);                 // Page index
    push(FI_INSTANT_DATA);            // Instant data
    push(COMMAND_DAILY_LOAD_PROFILE); // Command - DLP
    push(0x00);                       // Sub-command
    push(0x00);                       // Data index

    // ---- Only for first page ----
    if (page_index == 0)
    {
        time_t start_time, end_time;
        this->GetYesterdayRange(start_time, end_time);

        uint32_t start_secs = this->SecondsFromBase(start_time);
        uint32_t end_secs = this->SecondsFromBase(end_time);

        push(0x53);
        push((start_secs >> 24) & 0xFF);
        push((start_secs >> 16) & 0xFF);
        push((start_secs >> 8) & 0xFF);
        push(start_secs & 0xFF);

        push(0x45);
        push((end_secs >> 24) & 0xFF);
        push((end_secs >> 16) & 0xFF);
        push((end_secs >> 8) & 0xFF);
        push(end_secs & 0xFF);
    }

    packet[1] = static_cast<uint8_t>(pos);

    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
        checksum += packet[i];
    push(checksum);

    packet.resize(pos); // Final size

    return packet;
}

std::vector<uint8_t> Client::frame_dlms_blp_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    { packet[pos++] = value; };

    // Start constructing packet
    push(ATCMD_START_BYTE);           // Start byte
    push(0x00);                       // Length placeholder
    push(page_index);                 // Page index
    push(FI_INSTANT_DATA);            // Instant data
    push(COMMAND_BLOCK_LOAD_PROFILE); // Command - BLP
    push(0x00);                       // Sub-command
    push(0x00);                       // Data index

    // ---- Only for first page ----
    if (page_index == 0)
    {
        time_t start_time, end_time;
        this->GetPreviousHourRange(start_time, end_time);

        uint32_t start_secs = this->SecondsFromBase(start_time);
        uint32_t end_secs = this->SecondsFromBase(end_time);

        // Start time tag
        push(0x53);
        push((start_secs >> 24) & 0xFF);
        push((start_secs >> 16) & 0xFF);
        push((start_secs >> 8) & 0xFF);
        push(start_secs & 0xFF);

        // End time tag
        push(0x45);
        push((end_secs >> 24) & 0xFF);
        push((end_secs >> 16) & 0xFF);
        push((end_secs >> 8) & 0xFF);
        push(end_secs & 0xFF);
    }

    packet[1] = static_cast<uint8_t>(pos);

    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
        checksum += packet[i];
    push(checksum);

    packet.resize(pos); // Final size

    return packet;
}

std::vector<uint8_t> Client::frame_dlms_bhp_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // ── Build packet ──────────────────────────────────────────────────────
    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    { packet[pos++] = value; };

    push(ATCMD_START_BYTE);        // start byte
    push(0x0C);                    // length placeholder
    push(page_index);              // page index
    push(FI_INSTANT_DATA);         // instant data
    push(COMMAND_BILLING_PROFILE); // command — billing profile
    push(0x00);                    // sub-command
    push(0x00);                    // data index
    push(0x49);                    // index
    push(0x00);

    // ── Push current_entries as record index (low byte) ───────────────────
    // If current_entries fits in uint8_t use directly, else clamp to 0xFF
    uint8_t record_index = (this->current_entries <= 0xFF)
                               ? static_cast<uint8_t>(this->current_entries)
                               : 0xFF;
    push(record_index); // record index from DB

    push(0x43); // selector
    push(0x01); // count = 1

    // ── Checksum ──────────────────────────────────────────────────────────
    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; i++)
        checksum += packet[i];
    push(checksum);

    packet.resize(pos);

    this->print_and_log("%s: packet built len=%zu record_index=%u\n",
                        __FUNCTION__, pos, record_index);
    return packet;
}

std::vector<uint8_t>
Client::frame_dlms_all_tamper_event_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    { packet[pos++] = value; };

    push(ATCMD_START_BYTE);      // Start byte
    push(0x07);                  // Length placeholder
    push(page_index);            // Page index
    push(FI_INSTANT_DATA);       // Instant data
    push(COMMAND_EVENT_PROFILE); // Command - Event profile
    if (this->all_tamper_state == ClientAllTamperState::VOLTAGE)
        push(0x11); // Command - Voltage event profile
    else if (this->all_tamper_state == ClientAllTamperState::CURRENT)
        push(0x12); // Command - Current event profile
    else if (this->all_tamper_state == ClientAllTamperState::POWER)
        push(0x13); // Command - Power event profile
    else if (this->all_tamper_state == ClientAllTamperState::TRANSACTION)
        push(0x14); // Command - Transaction event profile
    else if (this->all_tamper_state == ClientAllTamperState::OTHER)
        push(0x15); // Command - Other event profile
    else if (this->all_tamper_state == ClientAllTamperState::NON_ROLLOVER)
        push(0x16); // Command - Non-rollover event profile
    else if (this->all_tamper_state == ClientAllTamperState::CONTROL)
        push(0x17); // Command - Control event profile

    push(0x00); // Data index

    uint8_t checksum = 0;
    for (uint8_t b : packet)
    {
        checksum += b;
    }
    push(checksum);

    packet.resize(pos); // Final size
    return packet;
}

std::vector<uint8_t>
Client::frame_dlms_voltage_event_command_packet(uint8_t page_index)
{

    this->print_and_log("%s start\n", __FUNCTION__);
    uint8_t record_count = this->num_of_records;
    uint8_t start_record = this->start_record_index;

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    {
        packet[pos++] = value;
    };

    push(ATCMD_START_BYTE);
    push(0x0C); // Length placeholder
    push(page_index);
    push(FI_INSTANT_DATA);
    push(COMMAND_EVENT_PROFILE);
    push(0x01); // Sub-command - Voltage event
    push(0x00);
    push(0x49);
    push(0x00);

    push(start_record);
    push(0x43);
    push(record_count);

    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
    {
        checksum += packet[i];
    }
    push(checksum);

    packet.resize(pos);
    return packet;
}

std::vector<uint8_t>
Client::frame_dlms_current_event_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    uint8_t record_count = this->num_of_records;
    uint8_t start_record = this->start_record_index;

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    {
        packet[pos++] = value;
    };

    push(ATCMD_START_BYTE);      // Start byte
    push(0x0C);                  // Length placeholder
    push(page_index);            // Page index
    push(FI_INSTANT_DATA);       // Instant data
    push(COMMAND_EVENT_PROFILE); // Command - Event profile
    push(0x02);                  // Sub-command current event
    push(0x00);                  // Data index
    push(0x49);                  // Index
    push(0x00);

    push(start_record);
    push(0x43);
    push(record_count);

    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
    {
        checksum += packet[i];
    }
    push(checksum);

    packet.resize(pos); // Final size
    return packet;
}

std::vector<uint8_t>
Client::frame_dlms_power_event_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    uint8_t record_count = this->num_of_records;
    uint8_t start_record = this->start_record_index;

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    {
        packet[pos++] = value;
    };

    push(ATCMD_START_BYTE);      // Start byte
    push(0x0C);                  // Length placeholder
    push(page_index);            // Page index
    push(FI_INSTANT_DATA);       // Instant data
    push(COMMAND_EVENT_PROFILE); // Command - Event profile
    push(0x03);                  // Sub-command power event
    push(0x00);                  // Data index
    push(0x49);                  // Index
    push(0x00);

    push(start_record);
    push(0x43);
    push(record_count);

    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
    {
        checksum += packet[i];
    }
    push(checksum);

    packet.resize(pos);
    return packet;
}

std::vector<uint8_t>
Client::frame_dlms_transaction_event_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    uint8_t record_count = this->num_of_records;
    uint8_t start_record = this->start_record_index;

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    {
        packet[pos++] = value;
    };

    push(ATCMD_START_BYTE);      // Start byte
    push(0x0C);                  // Length placeholder
    push(page_index);            // Page index
    push(FI_INSTANT_DATA);       // Instant data
    push(COMMAND_EVENT_PROFILE); // Command - Event profile
    push(0x04);                  // Sub-command power event
    push(0x00);                  // Data index
    push(0x49);                  // Index
    push(0x00);

    push(start_record);
    push(0x43);
    push(record_count);

    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
    {
        checksum += packet[i];
    }
    push(checksum);

    packet.resize(pos); // Final size
    return packet;
}

std::vector<uint8_t>
Client::frame_dlms_other_event_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    uint8_t record_count = this->num_of_records;
    uint8_t start_record = this->start_record_index;

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    {
        packet[pos++] = value;
    };

    push(ATCMD_START_BYTE);
    push(0x0C); // Length placeholder
    push(page_index);
    push(FI_INSTANT_DATA);
    push(COMMAND_EVENT_PROFILE);
    push(0x05); // Sub-command - Other event
    push(0x00);
    push(0x49);
    push(0x00);

    push(start_record);
    push(0x43);
    push(record_count);

    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
    {
        checksum += packet[i];
    }
    push(checksum);

    packet.resize(pos); // Final size
    return packet;
}

std::vector<uint8_t>
Client::frame_dlms_non_rollover_event_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    uint8_t record_count = this->num_of_records;
    uint8_t start_record = this->start_record_index;

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    {
        packet[pos++] = value;
    };

    push(ATCMD_START_BYTE);
    push(0x0C); // Length placeholder
    push(page_index);
    push(FI_INSTANT_DATA);
    push(COMMAND_EVENT_PROFILE);
    push(0x06); // Sub-command - non-rollover event
    push(0x00);
    push(0x49);
    push(0x00);

    push(start_record);
    push(0x43);
    push(record_count);

    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
    {
        checksum += packet[i];
    }
    push(checksum);

    packet.resize(pos); // Final size
    return packet;
}

std::vector<uint8_t>
Client::frame_dlms_control_event_command_packet(uint8_t page_index)
{
    this->print_and_log("%s start\n", __FUNCTION__);
    uint8_t record_count = this->num_of_records;
    uint8_t start_record = this->start_record_index;

    std::vector<uint8_t> packet;
    packet.resize(128);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    {
        packet[pos++] = value;
    };

    push(ATCMD_START_BYTE);      // Start byte
    push(0x0C);                  // Length placeholder
    push(page_index);            // Page index
    push(FI_INSTANT_DATA);       // Instant data
    push(COMMAND_EVENT_PROFILE); // Command - Event profile
    push(0x07);                  // Sub-command power event
    push(0x00);                  // Data index
    push(0x49);                  // Index
    push(0x00);

    push(start_record);
    push(0x43);
    push(record_count);

    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
    {
        checksum += packet[i];
    }
    push(checksum);

    packet.resize(pos); // Final size
    return packet;
}

int Client::transmit_command_and_validate_response(std::vector<uint8_t> &buff,
                                                   uint8_t maxRetries)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    ssize_t rxLen = 0;
    uint8_t retry = 0;
    uint8_t buffer[4096] = {0};
    bool need_to_write = true;
    bool got_any_response = false;
    this->poll_timeout = 0;
    for (retry = 0; retry < maxRetries;)
    {
        // Check if gateway has disconnected
        if (this->gatewayStatus == Status::DISCONNECTED)
        {
            this->print_and_log("[transmit_command_and_validate_response(vector)] Gateway disconnected at retry %u, terminating loop\n",
                                retry);
            return FAILURE;
        }
        if (ODM_Flag == 1 || FUOTA_flag == 1 || Meter_Fuota_flag == 1)
        {
            this->print_and_log("[transmit_command_and_validate_response(vector)] ODM_Flag or FUOTA_flag or Meter_Fuota_flag set at retry %u, terminating loop\n", retry);
            return FAILURE;
        }

        this->print_and_log("Attempt %u of %u\n", retry + 1, maxRetries);

        if (this->stateInfo.currentState == ClientCurrentState::ALL_TAMPER_DATA)
        {
            set_recv_timeout_for_client(DLMS_TAMPER_PROFILE_TIMEOUT);
            this->poll_timeout = DLMS_TAMPER_PROFILE_TIMEOUT;
        }
        else
        {
            set_recv_timeout_for_client(DLMS_PROFILE_TIMEOUT);
            this->poll_timeout = DLMS_PROFILE_TIMEOUT;
        }

        if (need_to_write)
        {
            if (this->write_to_client_vector(buff) != SUCCESS)
            {
                this->print_and_log("Write to client failed\n");
                break;
            }
            need_to_write = false;
        }

        memset(buffer, 0, sizeof(buffer));
        rxLen = this->receive_data1(buffer, sizeof(buffer) - 1, this->endtime);

        if (rxLen > 0)
        {
            this->print_and_log("Received %zd bytes from gateway\n", rxLen);

            got_any_response = true;

            int ret = this->client_received_data(buffer, rxLen);

            if (ret == SUCCESS || ret == ENABLED || ret == NEXT_PAGE_PRESENT ||
                ret == DLMS_CONNECTION_FAILED || ret == DLMS_ERROR ||
                ret == DLMS_SUCCESS || ret == PAGE_INDEX_MISMATCH)
            {
                this->print_and_log("Received expected data from gateway\n");
                if (ret == DLMS_ERROR && buffer[rxLen - 2] == 0x04 && buffer[rxLen - 3] == 0x01)
                {
                    std::vector<uint8_t> local_buff = buff;
                    uint8_t previous_state = this->stateInfo.currentState;
                    this->print_and_log("DLMS error 260 received, handling it\n");
                    this->stateInfo.currentState = ClientCurrentState::SOFT_RESET;
                    if (!handle_dlms_error_260(local_buff.data(), local_buff.size()))
                    {
                        this->print_and_log("DLMS error 260 handling failed\n");
                        return FAILURE;
                    }
                    retry++;
                    this->stateInfo.currentState = previous_state;
                    need_to_write = true; // resend on next iteration
                    this->print_and_log("write again\n");
                    continue; // retry after handling DLMS error 260
                }
                if ((ret == DLMS_CONNECTION_FAILED && (buffer[rxLen - 2] == 0x01 && buffer[rxLen - 3] == 0x02)) || (buffer[rxLen - 2] == 0x03 && buffer[rxLen - 3] == 0x02))
                {
                    retry++;
                    need_to_write = true; // resend on next iteration
                    this->print_and_log("write again\n");
                    continue; // retry after handling DLMS connection failed (0x25)
                }
                return ret;
            }
            else if (ret == PMESH_COMMAND_IN_PROGRESS || ret == INVALID_SRC_ADDR ||
                     ret == PUSH_DATA_RECEIVED)
            {

                this->print_and_log("Retry %u: command in progress or invalid src addr "
                                    "or push data received\n",
                                    retry);

                if (ret == INVALID_SRC_ADDR || ret == PMESH_COMMAND_IN_PROGRESS)
                {
                    this->print_and_log(
                        "Will validate source address on next response\n");
                }

                this->need_to_validate_src_addr = true;
                continue;
            }
            else
            {
                this->print_and_log("Retry %u: unexpected data received\n", retry);
            }
        }
        else
        {
            if (this->gatewayStatus == Status::DISCONNECTED ||
                this->duplicate_gateway == true)
            {
                this->print_and_log("Stopping retries: gateway disconnected or "
                                    "duplicate connection detected\n");
                break;
            }
            this->print_and_log("Retry %u: no data received\n", retry);
        }

        retry++;
        need_to_write = true; // resend on next iteration
        this->print_and_log("write again\n");
    }

    if (maxRetries > 0 && !got_any_response)
    {
        this->gatewayStatus = Status::DISCONNECTED;
        this->print_and_log(
            "Disconnecting: no data received from gateway after %u retries\n",
            retry);
    }

    return FAILURE;
}

void Client::addManufacturer(
    const std::string &manufacturer,
    const std::map<std::pair<std::string, uint8_t>, int32_t> &values)
{
    manufacturer_scalar_map[manufacturer] = ManufacturerScalarData{values};

    this->print_and_log("Added manufacturer %s with %zu scalar entries\n",
                        manufacturer.c_str(), values.size());
}

void Client::addMeter(const std::string &meter_serial_no,
                      const std::string &manufacturer,
                      const std::string &firmware_version)
{
    meter_info_map[meter_serial_no] = MeterInfo{manufacturer, firmware_version};
}

int Client::processPacketType(uint8_t *rx_buf, int length)
{
    // Existing packet type checks
    if (Pmesh_packet_type == 0x03)
    {
        if (this->need_to_validate_src_addr == true)
        {
            this->need_to_validate_src_addr = false;
            if (this->validate_source_address(rx_buf) != SUCCESS)
            {
                this->print_and_log(
                    "[PKT SRC_ADDR] ❌ Source address validation FAILED\n");
                return INVALID_RESPONSE;
            }
        }
        if (rx_buf[2] != 0x03 && rx_buf[2] != 0x04)
        {
            this->print_and_log("[PKT INVALID SRC ADDR] ❌ Source address in packet does not match gateway's PAN ID\n");
            return INVALID_SRC_ADDR;
        }
        if (rx_buf[length - 1] == 0x00 && rx_buf[length - 2] == 0x1E)
        {
            this->print_and_log("RF buffer freed successfully\n");
            return RF_BUFFER_FREE_SUCCESS;
        }
    }
    if ((rx_buf[2] == 0x07 || rx_buf[2] == 0x03) && rx_buf[length - 1] == 0x06)
    {
        this->print_and_log("[PKT TIMEOUT]\n");
        return TIMEOUT_RECEIVED;
    }
    else if (rx_buf[2] == 0x08 && rx_buf[length - 3] == 0x01 &&
             rx_buf[length - 2] == 0x29 && rx_buf[length - 4] == 0x0E)
    {
        this->print_and_log("[PKT DLMS CHECKSUM ERROR]\n");
        return DLMS_CHECKSUM_ERROR;
    }
    else if (rx_buf[2] == 0x08 && rx_buf[length - 3] == 0x01 &&
             rx_buf[length - 2] == 0x25 && rx_buf[length - 4] == 0x0E)
    {
        this->print_and_log("[PKT DLMS CONNECTION FAILED]\n");
        return DLMS_CONNECTION_FAILED;
    }
    else if (rx_buf[2] == 0x08 &&
             ((rx_buf[23] == 0x02 && rx_buf[24] == 0x00) ||
              (rx_buf[23] == 0x02 && rx_buf[24] == 0x02)) &&
             rx_buf[21] == 0x00)
    {
        this->print_and_log("[PKT DLMS CONNECTION SUCCESS]\n");
        return DLMS_SUCCESS;
    }
    else if (rx_buf[2] == 0x08 &&
             ((rx_buf[23] == 0x02 && rx_buf[24] == 0x01) ||
              (rx_buf[23] == 0x02 && rx_buf[24] == 0x03)) &&
             rx_buf[21] == 0x00)
    {
        this->print_and_log("[PKT DLMS CONNECTION FAILED (0X38/0X40)]\n");
        return DLMS_CONNECTION_FAILED;
    }
    else if (rx_buf[2] == 0x08 && rx_buf[24] == 0x0E)
    {
        this->print_and_log("[PKT DLMS ERROR]\n");
        if (rx_buf[25] == 0x01 && rx_buf[26] == 0x28 && this->stateInfo.targetState == ClientTargetState::PULL && this->stateInfo.currentState == ClientCurrentState::DAILY_LOAD)
        {
            this->print_and_log("[EMPTY OBJECT WHILE PULLING DATA]\n");
            Empty_object_flag = 1;
        }
        return DLMS_ERROR;
    }
    else if ((rx_buf[2] == 0x07 || rx_buf[2] == 0x03) &&
             rx_buf[length - 1] == 0x07)
    {
        this->print_and_log("[PKT COMMAND IN PROGRESS(0X07)]\n");
        return COMMAND_IN_PROGRESS;
    }
    else if (rx_buf[2] == 0x07 || rx_buf[2] == 0x0D || rx_buf[2] == 0x03)
    {
        this->print_and_log("[❌PMESH ERROR]\n");
        return PMESH_ERROR;
    }
    // Valid packet check
    else if ((rx_buf[0] == HES_START_BYTE) && (rx_buf[1] + 1) == length &&
             (rx_buf[2] == 0x08 || rx_buf[2] == 0x0E))
    {
        if (this->need_to_validate_src_addr == true)
        {
            this->need_to_validate_src_addr = false;
            if (this->validate_source_address(rx_buf) != SUCCESS)
            {
                this->print_and_log(
                    "[PKT SRC_ADDR] ❌ Source address validation FAILED\n");
                return INVALID_RESPONSE;
            }
        }
        this->print_and_log("[PKT SUCCESS] ✅ Valid packet confirmed\n");
        return SUCCESS;
    }
    // Commission packet validation
    else if (rx_buf[2] == MESH_COMMISSION_PACKET_RESPONSE &&
             rx_buf[0] == HES_START_BYTE)
    {
        if (this->need_to_validate_src_addr == true)
        {
            this->need_to_validate_src_addr = false;
            if (this->validate_source_address(rx_buf) != SUCCESS)
            {
                this->print_and_log(
                    "[PKT SRC_ADDR] ❌ Source address validation FAILED\n");
                return INVALID_RESPONSE;
            }
        }
        if (Pmesh_packet_type == 0x03)
        {
            if (rx_buf[2] != 0x03 && rx_buf[2] != 0x04)
            {
                this->print_and_log("[PKT INVALID SRC ADDR] ❌ Source address in packet does not match gateway's PAN ID\n");
                return INVALID_SRC_ADDR;
            }
            if (rx_buf[length - 1] == 0x00 && rx_buf[length - 2] == 0x1E)
            {
                this->print_and_log("RF buffer freed successfully\n");
                return RF_BUFFER_FREE_SUCCESS;
            }
        }
        return SUCCESS;
    }
    else if ((rx_buf[2] == FUOTA_RESPONSE ||
              rx_buf[2] == FUOTA_PARENT_CMD ||
              rx_buf[2] == FUOTA_PARENT_RESP) &&
             rx_buf[0] == HES_START_BYTE)
    { // 08012026 - Handle all FUOTA response packet types
        if (this->need_to_validate_src_addr == true)
        {
            this->need_to_validate_src_addr = false;
            if (this->validate_source_address(rx_buf) != SUCCESS)
            {
                this->print_and_log(
                    "[PKT SRC_ADDR] ❌ Source address validation FAILED (pkt_type=0x%02X)\n",
                    rx_buf[2]);
                return INVALID_RESPONSE;
            }
        }
        return SUCCESS;
    }

    this->print_and_log("❌[PKT UNKNOWN] \n");
    return FAILURE;
}

bool Client::process_NP_case()
{
    char query_buf[MAX_QUERY_BUFFER] = {0};

    this->validate_NP_for_db();

    this->print_and_log("Inserting Nameplate Profile Success to DB\n");
    this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                               SUCCESS_STATUS, 1);

    std::string meter_serial_number = std::string((char *)this->name_plate.data[NP_METER_SERIALNUMBER][0]
                                                      .getOctetString()
                                                      .data(),
                                                  this->name_plate.data[NP_METER_SERIALNUMBER][0].getOctetString().size());
    int meter_type = this->get_dlms_parameter_config(this->DB_parameter.meter_serial_no);
    int meter_fw_index = 0;
    meter_fw_index = meter_type == 7 ? 8 : 3;

    // Debug prints
    this->print_and_log("[METER TYPE]  : %d\n", meter_type);
    this->print_and_log(
        "[DEBUG NP] meter_serial_number: %s\n",
        meter_serial_number.c_str());
    this->print_and_log("[DEBUG NP] meter_mac_address: %s\n",
                        this->DB_parameter.meter_mac_address.c_str());
    this->print_and_log("[DEBUG NP] gateway_id: %s\n",
                        this->DB_parameter.gateway_id.c_str());
    this->print_and_log(
        "[DEBUG NP] device_id: %s\n",
        std::string(
            (char *)this->name_plate.data[NP_DEVICE_ID][0]
                .getOctetString()
                .data(),
            this->name_plate.data[NP_DEVICE_ID][0].getOctetString().size())
            .c_str());
    this->print_and_log(
        "[DEBUG NP] manufacturer_name: %s\n",
        std::string(
            (char *)this->name_plate.data[NP_MANUFACTURE_NAME][0]
                .getOctetString()
                .data(),
            this->name_plate.data[NP_MANUFACTURE_NAME][0].getOctetString().size())
            .c_str());

    this->print_and_log(
        "[DEBUG NP] firmware_version_for_meter: %s\n",
        std::string(
            (char *)this->name_plate.data[meter_fw_index][0]
                .getOctetString()
                .data(),
            this->name_plate.data[meter_fw_index][0].getOctetString().size())
            .c_str());

    this->print_and_log(
        "[DEBUG NP] firmware_version_for_meter: %s\n",
        std::string(
            (char *)this->name_plate.data[NP_METER_FIRMWARE][0]
                .getOctetString()
                .data(),
            this->name_plate.data[NP_METER_FIRMWARE][0].getOctetString().size())
            .c_str());

    this->print_and_log(
        "[DEBUG NP] meter_type: %d\n",
        static_cast<int>(
            this->name_plate.data[NP_METER_PHASE][0].getAsFloat(1.0)) /
            6);
    this->print_and_log(
        "[DEBUG NP] category: %s\n",
        std::string(
            (char *)this->name_plate.data[NP_CATEGORY][0].getOctetString().data(),
            this->name_plate.data[NP_CATEGORY][0].getOctetString().size())
            .c_str());
    this->print_and_log(
        "[DEBUG NP] current_rating: %s\n",
        std::string(
            (char *)this->name_plate.data[NP_CURRENT_RATING][0]
                .getOctetString()
                .data(),
            this->name_plate.data[NP_CURRENT_RATING][0].getOctetString().size())
            .c_str());
    this->print_and_log(
        "[DEBUG NP] meter_manufacture_year: %s\n",
        this->name_plate.data[NP_MANUFACTURE_YEAR][0].to_string().c_str());
    this->print_and_log("[DEBUG NP] last_download_time: %s\n",
                        this->DB_parameter.last_download_time.c_str());
    this->print_and_log("[DEBUG NP] request_id: %zu\n",
                        this->DB_parameter.req_id);
    this->print_and_log("[DEBUG NP] push_alaram: %d\n", 0);

    snprintf(
        query_buf, sizeof(query_buf),
        "INSERT INTO "
        "name_plate_data(meter_serial_number,meter_mac_address,gateway_id,device_"
        "id,"
        "manufacturer_name,firmware_version_for_meter,meter_type,category,"
        "current_rating,meter_manufacture_year,"
        "last_download_time,request_id,push_alaram) "
        "VALUES('%s','%s','%s','%s','%s','%s',%d,'%s','%s','%s','%s',%zu,%d)",
        // 13 VALUES
        std::string((char *)this->name_plate.data[NP_METER_SERIALNUMBER][0]
                        .getOctetString()
                        .data(),
                    this->name_plate.data[NP_METER_SERIALNUMBER][0]
                        .getOctetString()
                        .size())
            .c_str(),
        this->DB_parameter.meter_mac_address.c_str(),
        this->DB_parameter.gateway_id.c_str(),
        std::string(
            (char *)this->name_plate.data[NP_DEVICE_ID][0]
                .getOctetString()
                .data(),
            this->name_plate.data[NP_DEVICE_ID][0].getOctetString().size())
            .c_str(),
        std::string(
            (char *)this->name_plate.data[NP_MANUFACTURE_NAME][0]
                .getOctetString()
                .data(),
            this->name_plate.data[NP_MANUFACTURE_NAME][0].getOctetString().size())
            .c_str(),
        std::string(
            (char *)this->name_plate.data[meter_fw_index][0]
                .getOctetString()
                .data(),
            this->name_plate.data[meter_fw_index][0].getOctetString().size())
            .c_str(),
        static_cast<int>(
            this->name_plate.data[NP_METER_PHASE][0].getAsFloat(1.0)) /
            6,
        std::string(
            (char *)this->name_plate.data[NP_CATEGORY][0].getOctetString().data(),
            this->name_plate.data[NP_CATEGORY][0].getOctetString().size())
            .c_str(),
        std::string(
            (char *)this->name_plate.data[NP_CURRENT_RATING][0]
                .getOctetString()
                .data(),
            this->name_plate.data[NP_CURRENT_RATING][0].getOctetString().size())
            .c_str(),
        this->name_plate.data[NP_MANUFACTURE_YEAR][0].to_string().c_str(),
        this->DB_parameter.last_download_time.c_str(), this->DB_parameter.req_id,
        2);

    clear_profile_for_type(DATA_TYPE_NP);

    int db_result = execute_query(query_buf); // 0=SUCCESS, non-zero=FAILURE

    if (db_result == 0)
    { // ✅ SUCCESS
        this->print_and_log("[DB] 🗄️ INSERT ✅ | Type=%u | ReqID=%zu\n",
                            DATA_TYPE_NP, this->DB_parameter.req_id);
    }
    else
    { // ✅ FAILURE
        this->print_and_log("[DB] 🗄️ INSERT ❌ | Type=%u \n", DATA_TYPE_NP);
    }
    return true;
}

bool Client::process_IP_case()
{
    char query_buf[MAX_QUERY_BUFFER] = {0};
    uint8_t err_code = 1;

    int meter_type = this->get_dlms_parameter_config(this->DB_parameter.meter_serial_no);
    IP_Data_index load_lmt_val = meter_type == 8 ? static_cast<IP_Data_index>(26) : IP_LOAD_LIMIT_VALUE_KW;
    IP_Data_index load_lmt_status = meter_type == 8 ? static_cast<IP_Data_index>(25) : IP_LOAD_LIMIT_FUNCTION_STATUS;

    this->validate_IP_for_db();
    float voltage = convertScalar(
        getScalarValue(this->DB_parameter.meter_serial_no, "0100", IP_VOLTAGE));
    float phase_current = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_PHASE_CURRENT));
    float neutral_current = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_NEUTRAL_CURRENT));
    float signed_powerfactor = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_SIGNED_POWER_FACTOR));
    float frequency = convertScalar(
        getScalarValue(this->DB_parameter.meter_serial_no, "0100", IP_FREQUENCY));
    float cum_energy_kwh_import =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0100",
                                     IP_CUMULATIVE_ENERGY_IMPORT_KWH));
    float cum_energy_kvah_import =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0100",
                                     IP_CUMULATIVE_ENERGY_IMPORT_KVAH));
    float cum_energy_kwh_export =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0100",
                                     IP_CUMULATIVE_ENERGY_EXPORT_KWH));
    float cum_energy_kvah_export =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0100",
                                     IP_CUMULATIVE_ENERGY_EXPORT_KVAH));
    float apparent_power = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_APPARENT_POWER));
    float active_power = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_ACTIVE_POWER));
    float max_demand_kw = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_MAXIMUM_DEMAND_KW));
    float max_demand_kva = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_MAXIMUM_DEMAND_KVA));
    float power_on_duration = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_CUMULATIVE_POWER_ON));
    float tamper_count = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_CUMULATIVE_TAMPER_COUNT));
    float billing_count = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", IP_CUMULATIVE_BILLING_COUNT));
    float programming_count =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0100",
                                     IP_CUMULATIVE_PROGRAMMING_COUNT));
    float load_limit_value = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0100", load_lmt_val));

    this->print_and_log(
        "[SCALER VALUES] -> [VOLTAGE] = %f || [PHASE CURRENT] = %f || [NEUTRAL "
        "CURRENT] = %f || [SIGNED PF] = %f || [FREQ] = %f || [CUM_ENERGY KWH "
        "IMPORT] = %f || [CUM_ENERGY KVAH IMPORT] %f || [KWH EXPORT] = %f || "
        "[KVAH EXPORT] %f\n",
        voltage, phase_current, neutral_current, signed_powerfactor, frequency,
        cum_energy_kwh_import, cum_energy_kvah_import, cum_energy_kwh_export,
        cum_energy_kvah_export);

    auto get_bool = [&](IP_Data_index idx) -> int
    {
        return (this->IP.data[idx].size() > 0 && this->IP.data[idx][0].getAsBool())
                   ? 1
                   : 0;
    };
    auto get_float = [&](IP_Data_index idx, double scale) -> float
    {
        return (this->IP.data[idx].size() > 0)
                   ? this->IP.data[idx][0].getAsFloat(scale)
                   : 0.0f;
    };
    auto get_double = [&](IP_Data_index idx, double scale) -> double
    {
        return (this->IP.data[idx].size() > 0)
                   ? this->IP.data[idx][0].getAsDouble(scale)
                   : 0.0;
    };
    auto get_string = [&](IP_Data_index idx) -> std::string
    {
        return (this->IP.data[idx].size() > 0) ? this->IP.data[idx][0].getAsString()
                                               : "";
    };
    auto get_datetime = [&](IP_Data_index idx) -> std::string
    {
        if (this->IP.data[idx].size() > 0 &&
            !this->IP.data[idx][0].getOctetString().empty())
        {
            return parse_dlms_datetime(this->IP.data[idx][0].getOctetString().data());
        }
        return "";
    };

    int load_limit_sts = get_bool(load_lmt_status);
    this->print_and_log("Inserting Instantaneous Profile Success to DB\n");
    this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                               SUCCESS_STATUS, 1);
    Insert_receive_data_offset();

    // Debug prints
    this->print_and_log("[DEBUG IP] meter_serial_number: %s\n",
                        this->DB_parameter.meter_serial_no.c_str());
    this->print_and_log("[DEBUG IP] meter_mac_address: %s\n",
                        this->DB_parameter.meter_mac_address.c_str());
    this->print_and_log("[DEBUG IP] gateway_id: %s\n",
                        this->DB_parameter.gateway_id.c_str());
    this->print_and_log("[DEBUG IP] meter_rtc_time: %s\n",
                        get_string(IP_RTC).c_str());
    this->print_and_log("[DEBUG IP] voltage: %.2f\n",
                        get_float(IP_VOLTAGE, voltage));
    this->print_and_log("[DEBUG IP] phase_current: %.2f\n",
                        get_float(IP_PHASE_CURRENT, phase_current));
    this->print_and_log("[DEBUG IP] neutral_current: %.2f\n",
                        get_float(IP_NEUTRAL_CURRENT, neutral_current));
    this->print_and_log("[DEBUG IP] signed_powerfactor: %.2f\n",
                        get_float(IP_SIGNED_POWER_FACTOR, signed_powerfactor));
    this->print_and_log("[DEBUG IP] frequency: %.2f\n",
                        get_float(IP_FREQUENCY, frequency));
    this->print_and_log("[DEBUG IP] apparent_power_kva: %.2f\n",
                        get_float(IP_APPARENT_POWER, apparent_power));
    this->print_and_log("[DEBUG IP] active_power_kw: %.2f\n",
                        get_float(IP_ACTIVE_POWER, active_power));
    this->print_and_log("[DEBUG IP] cum_energy_kwh_import: %.2f\n",
                        get_float(IP_CUMULATIVE_ENERGY_IMPORT_KWH,
                                  cum_energy_kwh_import));
    this->print_and_log("[DEBUG IP] cum_energy_kvah_import: %.2f\n",
                        get_float(IP_CUMULATIVE_ENERGY_IMPORT_KVAH,
                                  cum_energy_kvah_import));
    this->print_and_log("[DEBUG IP] maximum_demand_kw: %.2f\n",
                        get_float(IP_MAXIMUM_DEMAND_KW, max_demand_kw));
    this->print_and_log("[DEBUG IP] md_kw_datetime: %s\n",
                        get_datetime(IP_MAXIMUM_DEMAND_KW_DATE_TIME).c_str());
    this->print_and_log("[DEBUG IP] maximum_demand_kva: %.2f\n",
                        get_float(IP_MAXIMUM_DEMAND_KVA, max_demand_kva));
    this->print_and_log("[DEBUG IP] md_kva_datetime: %s\n",
                        get_datetime(IP_MAXIMUM_DEMAND_KVA_DATE_TIME).c_str());
    this->print_and_log("[DEBUG IP] cum_power_on_duration: %.2f\n",
                        get_float(IP_CUMULATIVE_POWER_ON, power_on_duration));
    this->print_and_log("[DEBUG IP] cum_tamper_count: %.2f\n",
                        get_float(IP_CUMULATIVE_TAMPER_COUNT, tamper_count));
    this->print_and_log("[DEBUG IP] cum_billing_count: %.2f\n",
                        get_float(IP_CUMULATIVE_BILLING_COUNT, billing_count));
    this->print_and_log(
        "[DEBUG IP] cum_programming_count: %.2f\n",
        get_double(IP_CUMULATIVE_PROGRAMMING_COUNT, programming_count));
    this->print_and_log(
        "[DEBUG IP] cum_energy_kwh_export: %.2f\n",
        get_float(IP_CUMULATIVE_ENERGY_EXPORT_KWH, cum_energy_kwh_export));
    this->print_and_log(
        "[DEBUG IP] cum_energy_kvah_export: %.2f\n",
        get_float(IP_CUMULATIVE_ENERGY_EXPORT_KVAH, cum_energy_kvah_export));
    this->print_and_log("[DEBUG IP] loadlimit_function_sts: %d\n",
                        load_limit_sts);
    this->print_and_log("[DEBUG IP] loadlimit_value_kw: %.2f\n",
                        get_float(load_lmt_val, load_limit_value));
    this->print_and_log("[DEBUG IP] last_download_time: %s\n",
                        this->DB_parameter.last_download_time.c_str());
    this->print_and_log("[DEBUG IP] request_id: %zu\n",
                        this->DB_parameter.req_id);
    this->print_and_log("[DEBUG IP] push_alaram: %d\n",
                        this->DB_parameter.push_alaram);
    this->print_and_log("[DEBUG IP] error_code: %d\n", err_code);

    snprintf(
        query_buf, sizeof(query_buf),
        "INSERT INTO dlms_ip_push_data("
        "meter_serial_number,meter_mac_address,gateway_id,meter_rtc_time,"
        "voltage,phase_current,neutral_current,signed_powerfactor,frequency,"
        "apparent_power_kva,active_power_kw,cum_energy_kwh_import,cum_energy_"
        "kvah_import,"
        "maximum_demand_kw,md_kw_datetime,maximum_demand_kva,md_kva_datetime,"
        "cum_power_on_duration,cum_tamper_count,cum_billing_count,cum_"
        "programming_count,"
        "cum_energy_kwh_export,cum_energy_kvah_export,loadlimit_function_sts,"
        "loadlimit_value_kw,last_download_time,request_id,push_alaram,error_code)"
        " " // 29 cols
        "VALUES('%s','%s','%s','%s',%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
        "%.2f,'%s',%.2f,'%s',%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%d,%.2f,'%s',%zu,%d,%"
        "d)",

        // 29 VALUES (matches columns):
        this->DB_parameter.meter_serial_no.c_str(),
        this->DB_parameter.meter_mac_address.c_str(),
        this->DB_parameter.gateway_id.c_str(), get_string(IP_RTC).c_str(),
        get_float(IP_VOLTAGE, voltage),
        get_float(IP_PHASE_CURRENT, phase_current),
        get_float(IP_NEUTRAL_CURRENT, neutral_current),
        get_float(IP_SIGNED_POWER_FACTOR, signed_powerfactor),
        get_float(IP_FREQUENCY, frequency),
        get_float(IP_APPARENT_POWER, apparent_power),
        get_float(IP_ACTIVE_POWER, active_power),
        get_float(IP_CUMULATIVE_ENERGY_IMPORT_KWH, cum_energy_kwh_import),
        get_float(IP_CUMULATIVE_ENERGY_IMPORT_KVAH, cum_energy_kvah_import),
        get_float(IP_MAXIMUM_DEMAND_KW, max_demand_kw),
        get_datetime(IP_MAXIMUM_DEMAND_KW_DATE_TIME).c_str(),
        get_float(IP_MAXIMUM_DEMAND_KVA, max_demand_kva),
        get_datetime(IP_MAXIMUM_DEMAND_KVA_DATE_TIME).c_str(),
        get_float(IP_CUMULATIVE_POWER_ON, power_on_duration),
        get_float(IP_CUMULATIVE_TAMPER_COUNT, tamper_count),
        get_float(IP_CUMULATIVE_BILLING_COUNT, billing_count),
        get_float(IP_CUMULATIVE_PROGRAMMING_COUNT, programming_count),
        get_float(IP_CUMULATIVE_ENERGY_EXPORT_KWH, cum_energy_kwh_export),
        get_float(IP_CUMULATIVE_ENERGY_EXPORT_KVAH, cum_energy_kvah_export),
        load_limit_sts, // ✅  bool→int
        get_float(load_lmt_val, load_limit_value),
        this->DB_parameter.last_download_time.c_str(), this->DB_parameter.req_id,
        this->DB_parameter.push_alaram, err_code);

    clear_profile_for_type(DATA_TYPE_IP);

    int db_result = execute_query(query_buf); // 0=SUCCESS, non-zero=FAILURE

    if (db_result == 0)
    { // ✅ SUCCESS
        this->print_and_log("[DB] 🗄️ INSERT ✅ | Type=%u | ReqID=%zu\n",
                            DATA_TYPE_IP, this->DB_parameter.req_id);
    }
    else
    { // ✅ FAILURE
        this->print_and_log("[DB] 🗄️ INSERT ❌ | Type=%u \n", DATA_TYPE_IP);
    }
    return true;
}

bool Client::process_BHP_case(uint8_t download_data_type)
{
    char query_buf[MAX_QUERY_BUFFER] = {0};
    uint8_t err_code = 1;

    this->validate_BH_for_db();
    this->print_and_log("Billing History Profile\n");
    this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                               SUCCESS_STATUS, 1);

    // ✅ ALL BHP scalar values (except strings)
    float bhp_avg_pwr_factor = convertScalar(
        getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                       BHP_AVERAGE_POWER_FACTOR_FOR_BILLING_PERIOD));
    float bhp_cum_energy_kwh_import =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_IMPORT_KWH));
    float bhp_cum_energy_kwh_tz1 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ1_KWH));
    float bhp_cum_energy_kwh_tz2 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ2_KWH));
    float bhp_cum_energy_kwh_tz3 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ3_KWH));
    float bhp_cum_energy_kwh_tz4 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ4_KWH));
    float bhp_cum_energy_kwh_tz5 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ5_KWH));
    float bhp_cum_energy_kwh_tz6 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ6_KWH));
    float bhp_cum_energy_kwh_tz7 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ7_KWH));
    float bhp_cum_energy_kwh_tz8 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ8_KWH));
    float bhp_cum_energy_kvah_import =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_IMPORT_KVAH));
    float bhp_cum_energy_kvah_tz1 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ1_KVAH));
    float bhp_cum_energy_kvah_tz2 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ2_KVAH));
    float bhp_cum_energy_kvah_tz3 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ3_KVAH));
    float bhp_cum_energy_kvah_tz4 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ4_KVAH));
    float bhp_cum_energy_kvah_tz5 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ5_KVAH));
    float bhp_cum_energy_kvah_tz6 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ6_KVAH));
    float bhp_cum_energy_kvah_tz7 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ7_KVAH));
    float bhp_cum_energy_kvah_tz8 =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_TZ8_KVAH));
    float bhp_max_demand_kw = convertScalar(
        getScalarValue(this->DB_parameter.meter_serial_no, "0200", BHP_MD_KW));
    float bhp_max_demand_kva = convertScalar(
        getScalarValue(this->DB_parameter.meter_serial_no, "0200", BHP_MD_KVA));
    float bhp_cum_energy_kwh_export =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_EXPORT_KWH));
    float bhp_cum_energy_kvah_export =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_CUMULATIVE_ENERGY_EXPORT_KVAH));
    float bhp_billing_power_on_duration =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0200",
                                     BHP_BILLING_POWER_ON_DURATION));

    const size_t n = this->BH.data[BHP_BILLING_DATE_IMPORT_MODE].size();
    for (size_t i = 0; i < n; ++i)
    {

        std::string date_time =
            (this->BH.data[BHP_BILLING_DATE_IMPORT_MODE].size() > i &&
             !this->BH.data[BHP_BILLING_DATE_IMPORT_MODE][i]
                  .getOctetString()
                  .empty())
                ? parse_dlms_datetime(this->BH.data[BHP_BILLING_DATE_IMPORT_MODE][i]
                                          .getOctetString()
                                          .data())
                : "";
        std::string MD_KW =
            (this->BH.data[BHP_MD_KW_DATE_AND_TIME].size() > i &&
             !this->BH.data[BHP_MD_KW_DATE_AND_TIME][i].getOctetString().empty())
                ? parse_dlms_datetime(this->BH.data[BHP_MD_KW_DATE_AND_TIME][i]
                                          .getOctetString()
                                          .data())
                : "";
        std::string MD_KVA =
            (this->BH.data[BHP_MD_KVA_DATE_AND_TIME].size() > i &&
             !this->BH.data[BHP_MD_KVA_DATE_AND_TIME][i].getOctetString().empty())
                ? parse_dlms_datetime(this->BH.data[BHP_MD_KVA_DATE_AND_TIME][i]
                                          .getOctetString()
                                          .data())
                : "";
        // ✅ Debug prints using scalar values as scale
        this->print_and_log("[DEBUG BHP %zu] meter_mac_address: %s\n", i,
                            this->DB_parameter.meter_mac_address.c_str());
        this->print_and_log("[DEBUG BHP %zu] meter_serial_number: %s\n", i,
                            this->DB_parameter.meter_serial_no.c_str());
        this->print_and_log("[DEBUG BHP %zu] gateway_id: %s\n", i,
                            this->DB_parameter.gateway_id.c_str());
        this->print_and_log("[DEBUG BHP %zu] billing_date_import_mode: %s\n", i,
                            date_time.c_str());
        this->print_and_log(
            "[DEBUG BHP %zu] average_pwr_factor_for_billing_period: %.2f\n", i,
            this->BH.data[BHP_AVERAGE_POWER_FACTOR_FOR_BILLING_PERIOD][i]
                .getAsFloat(bhp_avg_pwr_factor));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kwh_import: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_IMPORT_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_import));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kwh_tz1: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_TZ1_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_tz1));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kwh_tz2: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_TZ2_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_tz2));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kwh_tz3: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_TZ3_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_tz3));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kwh_tz4: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_TZ4_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_tz4));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kwh_tz5: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_TZ5_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_tz5));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kwh_tz6: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_TZ6_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_tz6));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kwh_tz7: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_TZ7_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_tz7));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kwh_tz8: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_TZ8_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_tz8));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_energy_kvah_import: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_IMPORT_KVAH][i].getAsFloat(
                bhp_cum_energy_kvah_import));
        this->print_and_log(
            "[DEBUG BHP %zu] max_demand_kw: %.2f\n", i,
            this->BH.data[BHP_MD_KW][i].getAsFloat(bhp_max_demand_kw));
        this->print_and_log(
            "[DEBUG BHP %zu] max_demand_kva: %.2f\n", i,
            this->BH.data[BHP_MD_KVA][i].getAsFloat(bhp_max_demand_kva));
        this->print_and_log("[DEBUG BHP %zu] md_kw_datetime: %s\n", i,
                            MD_KW.c_str());
        this->print_and_log("[DEBUG BHP %zu] md_kva_datetime: %s\n", i,
                            MD_KVA.c_str());
        this->print_and_log(
            "[DEBUG BHP %zu] cum_active_energy_kwh_export: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_EXPORT_KWH][i].getAsFloat(
                bhp_cum_energy_kwh_export));
        this->print_and_log(
            "[DEBUG BHP %zu] cum_apparent_energy_kvah_export: %.2f\n", i,
            this->BH.data[BHP_CUMULATIVE_ENERGY_EXPORT_KVAH][i].getAsFloat(
                bhp_cum_energy_kvah_export));
        this->print_and_log(
            "[DEBUG BHP %zu] billing_power_on_duration: %.2f\n", i,
            this->BH.data[BHP_BILLING_POWER_ON_DURATION][i].getAsDouble(
                bhp_billing_power_on_duration));
        this->print_and_log("[DEBUG BHP %zu] last_download_time: %s\n", i,
                            this->DB_parameter.last_download_time.c_str());
        this->print_and_log("[DEBUG BHP %zu] request_id: %zu\n", i,
                            this->DB_parameter.req_id);
        this->print_and_log("[DEBUG BHP %zu] push_alaram: %d\n", i,
                            this->DB_parameter.push_alaram);
        this->print_and_log("[DEBUG BHP %zu] error_code: %d\n", i, err_code);

        snprintf(query_buf, sizeof(query_buf),
                 "INSERT INTO dlms_history_data("
                 "meter_mac_address,meter_serial_number,gateway_id,billing_date_"
                 "import_mode,"
                 "average_pwr_factor_for_billing_period,cum_energy_kwh_import,"
                 "cum_energy_kwh_tz1,cum_energy_kwh_tz2,cum_energy_kwh_tz3,cum_"
                 "energy_kwh_tz4,"
                 "cum_energy_kwh_tz5,cum_energy_kwh_tz6,cum_energy_kwh_tz7,cum_"
                 "energy_kwh_tz8,"
                 "cum_energy_kvah_import,cum_energy_kvah_tz1,cum_energy_kvah_tz2,"
                 "cum_energy_kvah_tz3,cum_energy_kvah_tz4,cum_energy_kvah_tz5,"
                 "cum_energy_kvah_tz6,cum_energy_kvah_tz7,cum_energy_kvah_tz8,"
                 "max_demand_kw,max_demand_kva,md_kw_datetime,md_kva_datetime,"
                 "cum_active_energy_kwh_export,cum_apparent_energy_kvah_export,"
                 "billing_power_on_duration,last_download_time,request_id,push_"
                 "alaram,error_code) "
                 "VALUES('%s','%s','%s','%s',%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%."
                 "2f,%.2f,%.2f,"
                 "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,'%s','%s',"
                 "%.2f,%.2f,%.2f,'%s',%zu,%d,%d)",

                 // ✅ 28 VALUES - using scalar values as scale
                 this->DB_parameter.meter_mac_address.c_str(),
                 this->DB_parameter.meter_serial_no.c_str(),
                 this->DB_parameter.gateway_id.c_str(), date_time.c_str(),

                 this->BH.data[BHP_AVERAGE_POWER_FACTOR_FOR_BILLING_PERIOD][i]
                     .getAsFloat(bhp_avg_pwr_factor),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_IMPORT_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_import),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ1_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_tz1),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ2_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_tz2),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ3_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_tz3),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ4_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_tz4),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ5_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_tz5),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ6_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_tz6),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ7_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_tz7),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ8_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_tz8),

                 this->BH.data[BHP_CUMULATIVE_ENERGY_IMPORT_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_import),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ1_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_tz1),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ2_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_tz2),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ3_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_tz3),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ4_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_tz4),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ5_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_tz5),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ6_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_tz6),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ7_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_tz7),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_TZ8_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_tz8),

                 this->BH.data[BHP_MD_KW][i].getAsFloat(bhp_max_demand_kw),
                 this->BH.data[BHP_MD_KVA][i].getAsFloat(bhp_max_demand_kva),
                 MD_KW.c_str(), MD_KVA.c_str(),

                 this->BH.data[BHP_CUMULATIVE_ENERGY_EXPORT_KWH][i].getAsFloat(
                     bhp_cum_energy_kwh_export),
                 this->BH.data[BHP_CUMULATIVE_ENERGY_EXPORT_KVAH][i].getAsFloat(
                     bhp_cum_energy_kvah_export),
                 this->BH.data[BHP_BILLING_POWER_ON_DURATION][i].getAsDouble(
                     bhp_billing_power_on_duration),
                 this->DB_parameter.last_download_time.c_str(),
                 this->DB_parameter.req_id, this->DB_parameter.push_alaram,
                 err_code);

        int db_result = execute_query(query_buf); // 0=SUCCESS, non-zero=FAILURE

        if (db_result == 0)
        { // ✅ SUCCESS
            this->print_and_log("[DB] 🗄️ INSERT ✅ | Type=%u | ReqID=%zu\n",
                                download_data_type, this->DB_parameter.req_id);
        }
        else
        { // ✅ FAILURE
            this->print_and_log("[DB] 🗄️ INSERT ❌ | Type=%u \n", download_data_type);
        }
    }
    clear_profile_for_type(download_data_type);
    return true;
}

bool Client::process_DLP_case(uint8_t download_data_type)
{
    char query_buf[MAX_QUERY_BUFFER] = {0};
    uint8_t err_code = 1;
    this->DB_parameter.push_alaram = 2; // ODM case - push alarm will be set to 2

    int ret = this->validate_DLP_for_db();
    if (ret == FAILURE)
    {
        this->print_and_log("Daily Load Profile validation failed\n");
        return false;
    }
    this->print_and_log("Daily Load Profile\n");
    this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                               SUCCESS_STATUS, 1);

    // ✅ ALL DLP scalar values (attribute "0300")
    float dlp_cum_energy_kwh_import =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0300",
                                     DLP_CUMULATIVE_ENERGY_IMPORT_KWH));
    float dlp_cum_energy_kvah_import =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0300",
                                     DLP_CUMULATIVE_ENERGY_IMPORT_KVAH));
    float dlp_cum_energy_kwh_export =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0300",
                                     DLP_CUMULATIVE_ENERGY_EXPORT_KWH));
    float dlp_cum_energy_kvah_export =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0300",
                                     DLP_CUMULATIVE_ENERGY_EXPORT_KVAH));

    const size_t n = this->DLP.data[DLP_RTC].size();
    for (size_t i = 0; i < n; ++i)
    {
        // ✅ Debug prints using scalar values as scale
        this->print_and_log("[DEBUG DLP %zu] meter_mac_address: %s\n", i,
                            this->DB_parameter.meter_mac_address.c_str());
        this->print_and_log("[DEBUG DLP %zu] meter_serial_number: %s\n", i,
                            this->DB_parameter.meter_serial_no.c_str());
        this->print_and_log("[DEBUG DLP %zu] gateway_id: %s\n", i,
                            this->DB_parameter.gateway_id.c_str());
        this->print_and_log("[DEBUG DLP %zu] real_time_clock: %s\n", i,
                            this->DLP.data[DLP_RTC][i].getAsString().c_str());
        this->print_and_log(
            "[DEBUG DLP %zu] cum_energy_kwh_import: %.2f\n", i,
            this->DLP.data[DLP_CUMULATIVE_ENERGY_IMPORT_KWH][i].getAsFloat(
                dlp_cum_energy_kwh_import));
        this->print_and_log(
            "[DEBUG DLP %zu] cum_energy_kvah_import: %.2f\n", i,
            this->DLP.data[DLP_CUMULATIVE_ENERGY_IMPORT_KVAH][i].getAsFloat(
                dlp_cum_energy_kvah_import));
        this->print_and_log(
            "[DEBUG DLP %zu] cum_energy_kwh_export: %.2f\n", i,
            this->DLP.data[DLP_CUMULATIVE_ENERGY_EXPORT_KWH][i].getAsFloat(
                dlp_cum_energy_kwh_export));
        this->print_and_log(
            "[DEBUG DLP %zu] cum_energy_kvah_export: %.2f\n", i,
            this->DLP.data[DLP_CUMULATIVE_ENERGY_EXPORT_KVAH][i].getAsFloat(
                dlp_cum_energy_kvah_export));
        this->print_and_log("[DEBUG DLP %zu] last_download_time: %s\n", i,
                            this->DB_parameter.last_download_time.c_str());
        this->print_and_log("[DEBUG DLP %zu] request_id: %zu\n", i,
                            this->DB_parameter.req_id);
        this->print_and_log("[DEBUG DLP %zu] push_alaram: %d\n", i,
                            this->DB_parameter.push_alaram);
        this->print_and_log("[DEBUG DLP %zu] error_code: %d\n", i, err_code);

        snprintf(
            query_buf, sizeof(query_buf),
            "INSERT INTO dlms_daily_load_push_profile("
            "meter_mac_address,meter_serial_number,gateway_id,real_time_clock,"
            "cum_energy_kwh_export,cum_energy_kvah_export,cum_energy_kwh_import,"
            "cum_energy_kvah_import,last_download_time,request_id,push_alaram,"
            "error_code) "
            "VALUES('%s','%s','%s','%s',%.2f,%.2f,%.2f,%.2f,'%s',%zu,%d,%d)",

            // 11 VALUES :
            this->DB_parameter.meter_mac_address.c_str(),
            this->DB_parameter.meter_serial_no.c_str(),
            this->DB_parameter.gateway_id.c_str(),
            this->DLP.data[DLP_RTC][i].getAsString().c_str(),
            this->DLP.data[DLP_CUMULATIVE_ENERGY_EXPORT_KWH][i].getAsFloat(
                dlp_cum_energy_kwh_export),
            this->DLP.data[DLP_CUMULATIVE_ENERGY_EXPORT_KVAH][i].getAsFloat(
                dlp_cum_energy_kvah_export),
            this->DLP.data[DLP_CUMULATIVE_ENERGY_IMPORT_KWH][i].getAsFloat(
                dlp_cum_energy_kwh_import),
            this->DLP.data[DLP_CUMULATIVE_ENERGY_IMPORT_KVAH][i].getAsFloat(
                dlp_cum_energy_kvah_import),
            this->DB_parameter.last_download_time.c_str(),
            this->DB_parameter.req_id, this->DB_parameter.push_alaram, err_code);
        int db_result = execute_query(query_buf); // 0=SUCCESS, non-zero=FAILURE

        if (db_result == 0)
        { // ✅ SUCCESS
            this->print_and_log("[DB] 🗄️ INSERT ✅ | Type=%u | ReqID=%zu\n",
                                download_data_type, this->DB_parameter.req_id);
        }
        else
        { // ✅ FAILURE
            this->print_and_log("[DB] 🗄️ INSERT ❌ | Type=%u \n", download_data_type);
        }
    }
    clear_profile_for_type(download_data_type);
    return true;
}

bool Client::process_BLP_case(uint8_t download_data_type)
{
    char query_buf[MAX_QUERY_BUFFER] = {0};
    uint8_t err_code = 1;

    this->validate_BLP_for_db();
    this->print_and_log("Block Load Profile\n");
    this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                               SUCCESS_STATUS, 1);

    // ✅ ALL BLP scalar values (attribute "0400")
    float blp_average_voltage = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0400", BLP_AVERAGE_VOLTAGE));
    float blp_block_energy_kwh_import = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0400", BLP_BLOCK_ENERGY_IMPORT_KWH));
    float blp_block_energy_kvah_import =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0400",
                                     BLP_BLOCK_ENERGY_IMPORT_KVAH));
    float blp_block_energy_kwh_export = convertScalar(getScalarValue(
        this->DB_parameter.meter_serial_no, "0400", BLP_BLOCK_ENERGY_EXPORT_KWH));
    float blp_block_energy_kvah_export =
        convertScalar(getScalarValue(this->DB_parameter.meter_serial_no, "0400",
                                     BLP_BLOCK_ENERGY_EXPORT_KVAH));

    const size_t n = this->BLP.data[BLP_RTC].size();
    for (size_t i = 0; i < n; ++i)
    {
        // ✅ Debug prints using scalar values as scale
        this->print_and_log("[DEBUG BLP %zu] meter_mac_address: %s\n", i,
                            this->DB_parameter.meter_mac_address.c_str());
        this->print_and_log("[DEBUG BLP %zu] meter_serial_number: %s\n", i,
                            this->DB_parameter.meter_serial_no.c_str());
        this->print_and_log("[DEBUG BLP %zu] gateway_id: %s\n", i,
                            this->DB_parameter.gateway_id.c_str());
        this->print_and_log("[DEBUG BLP %zu] real_time_clock: %s\n", i,
                            this->BLP.data[BLP_RTC][i].getAsString().c_str());
        this->print_and_log(
            "[DEBUG BLP %zu] average_voltage: %.2f\n", i,
            this->BLP.data[BLP_AVERAGE_VOLTAGE][i].getAsFloat(blp_average_voltage));
        this->print_and_log(
            "[DEBUG BLP %zu] block_energy_kwh_import: %.2f\n", i,
            this->BLP.data[BLP_BLOCK_ENERGY_IMPORT_KWH][i].getAsFloat(
                blp_block_energy_kwh_import));
        this->print_and_log(
            "[DEBUG BLP %zu] block_energy_kvah_import: %.2f\n", i,
            this->BLP.data[BLP_BLOCK_ENERGY_IMPORT_KVAH][i].getAsFloat(
                blp_block_energy_kvah_import));
        this->print_and_log(
            "[DEBUG BLP %zu] block_energy_kwh_export: %.2f\n", i,
            this->BLP.data[BLP_BLOCK_ENERGY_EXPORT_KWH][i].getAsFloat(
                blp_block_energy_kwh_export));
        this->print_and_log(
            "[DEBUG BLP %zu] block_energy_kvah_export: %.2f\n", i,
            this->BLP.data[BLP_BLOCK_ENERGY_EXPORT_KVAH][i].getAsFloat(
                blp_block_energy_kvah_export));
        this->print_and_log("[DEBUG BLP %zu] last_download_time: %s\n", i,
                            this->DB_parameter.last_download_time.c_str());
        this->print_and_log("[DEBUG BLP %zu] request_id: %zu\n", i,
                            this->DB_parameter.req_id);
        this->print_and_log("[DEBUG BLP %zu] push_alaram: %d\n", i,
                            this->DB_parameter.push_alaram);
        this->print_and_log("[DEBUG BLP %zu] error_code: %d\n", i, err_code);

        snprintf(
            query_buf, sizeof(query_buf),
            "INSERT INTO dlms_block_load_push_profile("
            "meter_mac_address,meter_serial_number,gateway_id,real_time_clock,"
            "average_voltage,block_energy_kwh_import,block_energy_kvah_import,"
            "block_energy_kwh_export,block_energy_kvah_export,"
            //  "average_current,"
            "last_download_time,request_id,push_alaram,error_code) "
            "VALUES('%s','%s','%s','%s',%.2f,%.2f,%.2f,%.2f,%.2f,'%s',%zu,%d,%"
            "d)", // add %.2f for average current from last 5 postion

            // 13 VALUES (perfect match):
            this->DB_parameter.meter_mac_address.c_str(),
            this->DB_parameter.meter_serial_no.c_str(),
            this->DB_parameter.gateway_id.c_str(),
            this->BLP.data[BLP_RTC][i].getAsString().c_str(),
            this->BLP.data[BLP_AVERAGE_VOLTAGE][i].getAsFloat(blp_average_voltage),
            this->BLP.data[BLP_BLOCK_ENERGY_IMPORT_KWH][i].getAsFloat(
                blp_block_energy_kwh_import),
            this->BLP.data[BLP_BLOCK_ENERGY_IMPORT_KVAH][i].getAsFloat(
                blp_block_energy_kvah_import),
            this->BLP.data[BLP_BLOCK_ENERGY_EXPORT_KWH][i].getAsFloat(
                blp_block_energy_kwh_export),
            this->BLP.data[BLP_BLOCK_ENERGY_EXPORT_KVAH][i].getAsFloat(
                blp_block_energy_kvah_export),
            this->DB_parameter.last_download_time.c_str(),
            this->DB_parameter.req_id, this->DB_parameter.push_alaram, err_code);

        int db_result = execute_query(query_buf); // 0=SUCCESS, non-zero=FAILURE

        if (db_result == 0)
        { // ✅ SUCCESS
            this->print_and_log("[DB] 🗄️ INSERT ✅ | Type=%u | ReqID=%zu\n",
                                download_data_type, this->DB_parameter.req_id);
        }
        else
        { // ✅ FAILURE
            this->print_and_log("[DB] 🗄️ INSERT ❌ | Type=%u \n", download_data_type);
        }
    }
    clear_profile_for_type(download_data_type);
    return true;
}

bool Client::process_AllEvents_case(uint8_t download_data_type)
{
    char query_buf[MAX_QUERY_BUFFER] = {0};
    uint8_t err_code = 1;

    this->print_and_log("Tamper Profile Summary\n");
    if (ODM_Flag)
    {
        this->stateInfo.targetState = ClientTargetState::IDLE;
    }
    if (this->stateInfo.targetState != ClientTargetState::PULL)
    {
        this->print_and_log("ODM_REQ\n");
        this->Update_dlms_on_demand_request_status(this->DB_parameter.req_id,
                                                   SUCCESS_STATUS, 1);
    }

    auto get_no_of_records = [this](uint8_t idx) -> uint16_t
    {
        if (this->event_data.data.count(idx) &&
            this->event_data.data[idx].size() >
                EVENT_DATA_INDEX_FIELD_NO_OF_RECORDS)
        {
            return static_cast<uint16_t>(
                this->event_data.data[idx][EVENT_DATA_INDEX_FIELD_NO_OF_RECORDS]
                    .getAsFloat(1.0));
        }
        return 0;
    };
    auto get_capture_period = [this](uint8_t idx) -> uint32_t
    {
        if (this->event_data.data.count(idx) &&
            this->event_data.data[idx].size() >
                EVENT_DATA_INDEX_FIELD_CAPTURE_PERIOD)
        {
            return static_cast<uint32_t>(
                this->event_data.data[idx][EVENT_DATA_INDEX_FIELD_CAPTURE_PERIOD]
                    .getAsFloat(1.0));
        }
        return 0;
    };
    auto get_current_entries = [this](uint8_t idx) -> uint32_t
    {
        if (this->event_data.data.count(idx) &&
            this->event_data.data[idx].size() >
                EVENT_DATA_INDEX_FIELD_CURRENT_ENTRIES)
        {
            return static_cast<uint32_t>(
                this->event_data.data[idx][EVENT_DATA_INDEX_FIELD_CURRENT_ENTRIES]
                    .getAsFloat(1.0));
        }
        return 0;
    };
    auto get_max_records = [this](uint8_t idx) -> uint32_t
    {
        if (this->event_data.data.count(idx) &&
            this->event_data.data[idx].size() >
                EVENT_DATA_INDEX_FIELD_MAX_RECORDS)
        {
            return static_cast<uint32_t>(
                this->event_data.data[idx][EVENT_DATA_INDEX_FIELD_MAX_RECORDS]
                    .getAsFloat(1.0));
        }
        return 0;
    };

    // Debug prints for ALL_EVENTS
    this->print_and_log("[DEBUG ALL_EVENTS] gateway_id: %s\n",
                        this->DB_parameter.gateway_id.c_str());
    this->print_and_log("[DEBUG ALL_EVENTS] meter_mac_address: %s\n",
                        this->DB_parameter.meter_mac_address.c_str());
    this->print_and_log("[DEBUG ALL_EVENTS] meter_serial_number: %s\n",
                        this->DB_parameter.meter_serial_no.c_str());
    this->print_and_log("[DEBUG ALL_EVENTS] voltage_no_of_records: %u\n",
                        get_no_of_records(0));
    this->print_and_log("[DEBUG ALL_EVENTS] voltage_period: %u\n",
                        get_capture_period(0));
    this->print_and_log("[DEBUG ALL_EVENTS] voltage_current_record: %u\n",
                        get_current_entries(0));
    this->print_and_log("[DEBUG ALL_EVENTS] voltage_max_records: %u\n",
                        get_max_records(0));
    // Similarly for others, but for brevity, skipping
    this->print_and_log("[DEBUG ALL_EVENTS] error_code: %d\n", err_code);
    this->print_and_log("[DEBUG ALL_EVENTS] request_id: %zu\n",
                        this->DB_parameter.req_id);
    this->print_and_log("[DEBUG ALL_EVENTS] last_download_time: %s\n",
                        this->DB_parameter.last_download_time.c_str());

    snprintf(query_buf, sizeof(query_buf),
             "INSERT INTO dlms_all_tamper("
             "gateway_id,meter_mac_address,meter_serial_number,"
             "voltage_no_of_records,voltage_period,voltage_current_record,"
             "voltage_max_records," // Voltage (Index 0)
             "current_no_of_records,current_period,current_current_record,"
             "current_max_records," // Current (Index 1)
             "power_no_of_records,power_period,power_current_record,power_max_"
             "records," // Power (Index 2)
             "transaction_no_of_records,transaction_period,transaction_current_"
             "record,transaction_max_records," // Transaction (Index 3)
             "non_roll_over_no_of_records,non_roll_over_period,non_roll_over_"
             "current_record,non_roll_over_max_records," // Non-Rollover (Index 4)
             "other_no_of_records,other_period,other_current_record,other_max_"
             "records," // Other (Index 5)
             "control_no_of_records,control_period,control_current_record,"
             "control_max_records," // Control (Index 6)
             "error_code,request_id,last_download_time) "
             "VALUES('%s','%s','%s',%u,%u,%u,%u, %u,%u,%u,%u, %u,%u,%u,%u, "
             "%u,%u,%u,%u, %u,%u,%u,%u, %u,%u,%u,%u, %u,%u,%u,%u, %d,%zu,'%s')",

             this->DB_parameter.gateway_id.c_str(),
             this->DB_parameter.meter_mac_address.c_str(),
             this->DB_parameter.meter_serial_no.c_str(),
             // Voltage - Index 0
             get_no_of_records(0), get_capture_period(0), get_current_entries(0),
             get_max_records(0),
             // Current - Index 1
             get_no_of_records(1), get_capture_period(1), get_current_entries(1),
             get_max_records(1),
             // Power - Index 2
             get_no_of_records(2), get_capture_period(2), get_current_entries(2),
             get_max_records(2),
             // Transaction - Index 3
             get_no_of_records(3), get_capture_period(3), get_current_entries(3),
             get_max_records(3),
             // Non-Rollover - Index 4
             get_no_of_records(4), get_capture_period(4), get_current_entries(4),
             get_max_records(4),
             // Other - Index 5
             get_no_of_records(5), get_capture_period(5), get_current_entries(5),
             get_max_records(5),
             // Control - Index 6
             get_no_of_records(6), get_capture_period(6), get_current_entries(6),
             get_max_records(6), err_code, this->DB_parameter.req_id,
             this->DB_parameter.last_download_time.c_str());

    int db_result = execute_query(query_buf); // 0=SUCCESS, non-zero=FAILURE

    if (db_result == 0)
    { // ✅ SUCCESS
        this->print_and_log("[DB] 🗄️ INSERT ✅ | Type=%u | ReqID=%zu\n",
                            download_data_type, this->DB_parameter.req_id);
    }
    else
    { // ✅ FAILURE
        this->print_and_log("[DB] 🗄️ INSERT ❌ | Type=%u \n", download_data_type);
    }
    clear_profile_for_type(download_data_type);
    return true;
}

// ----------------------------------------------------------------------------
// parse_dlp_dates
// Scans the DLMS payload (starting at 0x2B) for tags 0x53 (start) and 0x45 (end)
// and extracts the following 4‑byte big‑endian timestamps.
// Returns {start, end} or {0,0} if not found.
// ----------------------------------------------------------------------------
std::pair<uint32_t, uint32_t> Client::parse_dlp_dates(const uint8_t *dlms_payload, size_t len)
{
    uint32_t start_sec = 0, end_sec = 0;
    bool found_start = false, found_end = false;

    // Iterate over the payload (excluding the final checksum byte)
    for (size_t i = 0; i + 5 <= len; ++i)
    {
        if (dlms_payload[i] == 0x53 && !found_start)
        {
            // 4 bytes big-endian start timestamp
            start_sec = (static_cast<uint32_t>(dlms_payload[i + 1]) << 24) |
                        (static_cast<uint32_t>(dlms_payload[i + 2]) << 16) |
                        (static_cast<uint32_t>(dlms_payload[i + 3]) << 8) |
                        (static_cast<uint32_t>(dlms_payload[i + 4]));
            found_start = true;
            i += 4; // skip the 4 bytes we just read
        }
        else if (dlms_payload[i] == 0x45 && !found_end)
        {
            end_sec = (static_cast<uint32_t>(dlms_payload[i + 1]) << 24) |
                      (static_cast<uint32_t>(dlms_payload[i + 2]) << 16) |
                      (static_cast<uint32_t>(dlms_payload[i + 3]) << 8) |
                      (static_cast<uint32_t>(dlms_payload[i + 4]));
            found_end = true;
            i += 4;
        }
        if (found_start && found_end)
            break;
    }

    if (!found_start || !found_end)
    {
        this->print_and_log("%s: Failed to parse DLP timestamps (tags 0x53/0x45)\n", __FUNCTION__);
        return {0, 0};
    }

    return {start_sec, end_sec};
}

// ----------------------------------------------------------------------------
// frame_dlms_dlp_command_packet (overload with custom timestamps)
// Builds a DLMS command for Daily Load Profile using the given start and end
// timestamps (seconds since 2000-01-01). The packet format is identical to the
// existing function but with user-supplied dates.
// ----------------------------------------------------------------------------
std::vector<uint8_t> Client::frame_dlms_dlp_command_packet(uint8_t page_index,
                                                           uint32_t start_sec,
                                                           uint32_t end_sec)
{
    this->print_and_log("%s start (page=%u, start=0x%08X, end=0x%08X)\n",
                        __FUNCTION__, page_index, start_sec, end_sec);

    std::vector<uint8_t> packet;
    packet.reserve(64);
    size_t pos = 0;

    auto push = [&](uint8_t value)
    {
        if (pos < packet.size())
            packet[pos++] = value;
        else
        {
            packet.push_back(value);
            pos++;
        }
    };

    // ---- Header ----
    push(ATCMD_START_BYTE);           // 0x2B
    push(0x00);                       // length placeholder (will be set later)
    push(page_index);                 // page index
    push(FI_INSTANT_DATA);            // 0x0E
    push(COMMAND_DAILY_LOAD_PROFILE); // 0x03
    push(0x00);                       // sub-command
    push(0x00);                       // data index

    // ---- Only for first page ----
    if (page_index == 0)
    {
        // Tag for start time
        push(0x53);
        push((start_sec >> 24) & 0xFF);
        push((start_sec >> 16) & 0xFF);
        push((start_sec >> 8) & 0xFF);
        push(start_sec & 0xFF);

        // Tag for end time
        push(0x45);
        push((end_sec >> 24) & 0xFF);
        push((end_sec >> 16) & 0xFF);
        push((end_sec >> 8) & 0xFF);
        push(end_sec & 0xFF);
    }

    // ---- Set length field ----
    // pos now counts the number of bytes written (including start byte)
    // The length field is the number of bytes after the length field itself?
    // In the original code, they set packet[1] = pos, so it's the total bytes
    // including the start byte. That matches the earlier implementation.
    if (packet.size() > 1)
        packet[1] = static_cast<uint8_t>(pos);

    // ---- Compute checksum (sum of all bytes except the checksum itself) ----
    uint8_t checksum = 0;
    for (size_t i = 0; i < pos; ++i)
        checksum += packet[i];

    push(checksum);

    // Trim to actual size (pos includes the checksum now)
    packet.resize(pos);

    return packet;
}

// ----------------------------------------------------------------------------
// process_dlp_with_chunking
// Checks if the DLP command covers more than 5 days. If so, splits into
// 5‑day chunks, sends each, accumulates data, and inserts DB once all succeed.
// Returns SUCCESS on success, FAILURE otherwise.
// ----------------------------------------------------------------------------
int Client::process_dlp_with_chunking(uint8_t *buf, size_t length, int request_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // Extract DLMS start offset based on hop count
    uint8_t hop_count = buf[12];
    size_t DLMS_START;
    if (hop_count == 0 || hop_count == 1)
        DLMS_START = 0x11; // 17 bytes
    else
        DLMS_START = 17 + ((hop_count - 1) * 4);

    if (length <= DLMS_START + 8)
    {
        this->print_and_log("DLP packet too short to parse timestamps\n");
        return FAILURE;
    }

    const uint8_t *dlms_ptr = buf + DLMS_START;
    size_t dlms_len = length - DLMS_START;
    auto [start_sec, end_sec] = parse_dlp_dates(dlms_ptr, dlms_len);
    if (start_sec == 0 && end_sec == 0)
    {
        this->print_and_log("Could not parse DLP timestamps, skipping chunking\n");
        return FAILURE;
    }

    uint32_t days = (end_sec - start_sec) / 86400;
    const uint32_t MAX_DAYS = 5;
    if (days <= MAX_DAYS)
    {
        this->print_and_log("DLP range (%u day(s)) <= 5, sending as single command\n", days);
        int ret = process_single_dlp_command(buf, length, request_id);
        if (ret == SUCCESS)
        {
            this->update_odm_db(DATA_TYPE_DLP);
        }
        else if (ret == DLMS_ERROR_296_SKIP)
        {
            this->print_and_log("DLMS error 296 encountered, skipping DLP processing\n");
            this->Update_dlms_on_demand_request_status(request_id, DLMS_ERROR, 296);
        }
        return ret;
    }

    // ── Large range: split into 5-day chunks ─────────────────────────────────
    this->print_and_log("DLP date range spans %u days, splitting into 5-day chunks\n", days);

    std::vector<uint8_t> pmesh_header(buf, buf + DLMS_START);

    bool any_chunk_succeeded = false; // did at least one chunk return real data?

    uint32_t chunk_start = start_sec;

    while (chunk_start < end_sec)
    {
        uint32_t chunk_end = chunk_start + MAX_DAYS * 86400 - 1;
        if (chunk_end > end_sec)
            chunk_end = end_sec;

        this->print_and_log("DLP chunk: start=0x%08X end=0x%08X\n", chunk_start, chunk_end);

        // Build packet for this chunk
        std::vector<uint8_t> dlms_cmd = frame_dlms_dlp_command_packet(0, chunk_start, chunk_end);
        std::vector<uint8_t> new_packet;
        new_packet.insert(new_packet.end(), pmesh_header.begin(), pmesh_header.end());
        new_packet.insert(new_packet.end(), dlms_cmd.begin(), dlms_cmd.end());
        new_packet[1] = static_cast<uint8_t>(new_packet.size() - 1);

        int chunk_ret = process_single_dlp_command(new_packet.data(), new_packet.size(), request_id);

        if (chunk_ret == SUCCESS)
        {
            any_chunk_succeeded = true;
            // Data for this chunk is already written by process_single_dlp_command
            // (or its callee); mark progress and move on.
            this->print_and_log("DLP chunk 0x%08X–0x%08X succeeded\n", chunk_start, chunk_end);
        }
        else if (chunk_ret == DLMS_ERROR_296_SKIP)
        {
            // Meter has no data for this date window – skip silently, keep going.
            this->print_and_log("DLP chunk 0x%08X–0x%08X returned 296 (no data) – skipping\n",
                                chunk_start, chunk_end);
        }
        else
        {
            // Any other failure is a hard error – abort the entire request.
            this->print_and_log("DLP chunk 0x%08X–0x%08X failed (ret=%d), aborting\n",
                                chunk_start, chunk_end, chunk_ret);
            return FAILURE;
        }

        tx_page_index = 0;
        chunk_start = chunk_end + 1;
    }

    // ── Post-loop DB update ───────────────────────────────────────────────────
    if (any_chunk_succeeded)
    {
        this->print_and_log("All DLP chunks processed; at least one had data – updating DB\n");
        this->update_odm_db(DATA_TYPE_DLP);
    }
    else
    {
        // Every chunk returned 296: no data exists for the entire requested range.
        this->print_and_log("All DLP chunks returned 296 (no data for any range) – updating empty record\n");
        this->Update_dlms_on_demand_request_status(request_id, DLMS_ERROR, 296);
    }

    return SUCCESS;
}

int Client::process_single_dlp_command(uint8_t *buf, size_t length, int request_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // Store the original chunk command for clean restarts
    std::vector<uint8_t> original_command(buf, buf + length);

    // Local state
    uint8_t page_index = 1;
    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t once = true;
    uint8_t invalid_resp = 0;
    uint8_t dlms_retry_reset = 1;
    uint8_t dlms_checksum_error_retry = 1;
    uint8_t dlms_error_retry_count = 1; // NEW counter for DLMS error restarts
    this->retry = 1;
    int rxLen = 0;
    int res = 0;
    int ret = 0;

    uint8_t buffer[512] = {0};
    uint8_t current_path_index = 0;
    uint8_t max_paths = this->Path_count + 1;

    // Helper to update status on failure
    auto update_failure_status = [&](RequestStatus status, int16_t err_code = 0)
    {
        this->Update_dlms_on_demand_request_status(request_id, status, err_code);
        this->print_and_log("DLP chunk failed, updated status to %d\n", static_cast<int>(status));
    };

    // Send the packet
    if (write_to_client(buf, length) != SUCCESS)
    {
        this->print_and_log("Failed to send DLP chunk packet\n");
        update_failure_status(FAILED_NO_GW_RESPONSE);
        return FAILURE;
    }

    while (1)
    {
        if (this->gatewayStatus == Status::DISCONNECTED)
        {
            this->print_and_log("Gateway disconnected during DLP chunk\n");
            update_failure_status(FAILED_NO_GW_RESPONSE);
            return FAILURE;
        }

        memset(buffer, 0, sizeof(buffer));
        rxLen = this->receive_data1(buffer, sizeof(buffer), this->endtime);
        int poll_timeout = 0;
        if (rxLen < 0)
        {
            poll_timeout = 1;
        }
        if (rxLen > 0 || poll_timeout)
        {
            if (poll_timeout)
            {
                ret = POLL_TIMEOUT;
            }
            else
            {
                res = this->validate_response_buffer(buf, buffer);
                ret = res;
                if (res == SUCCESS)
                {
                    ret = this->client_received_data(buffer, rxLen);
                }
            }
            client_get_time(this->DB_parameter.last_download_time, 2);

            switch (ret)
            {
            case SUCCESS:
                this->retry = 1;
                this->print_and_log("DLP chunk success\n");
                return SUCCESS;

            case DLMS_SUCCESS:
                this->print_and_log("DLMS_SUCCESS - resending\n");
                if (!resend_packet(buf, length, request_id))
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                continue;

            case PMESH_ERROR:
                if (pmesh_retry == 3)
                {
                    this->print_and_log("PMESH error retry exhausted\n");
                    update_failure_status(FAILED_PMESH_ERROR);
                    return FAILURE;
                }
                pmesh_retry++;
                if (!resend_packet(buf, length, request_id))
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                continue;

            case TIMEOUT_RECEIVED:
                if (this->retry < 3)
                {
                    if (once)
                    {
                        once = false;
                    }
                    this->retry++;
                    if (!resend_packet(buf, length, request_id))
                    {
                        update_failure_status(FAILED_NO_GW_RESPONSE);
                        return FAILURE;
                    }
                    this->need_to_validate_src_addr = true;
                    continue;
                }
                // Try alternate paths
                if ((current_path_index + 1) < max_paths)
                {
                    current_path_index++;
                    this->retry = 1;
                    std::vector<uint8_t> new_dest;
                    uint8_t new_hop = 0;
                    if (!get_dest_address_by_index(new_dest, new_hop, this->Paths, current_path_index))
                    {
                        update_failure_status(FAILED_RF_TIMEOUT);
                        return FAILURE;
                    }
                    if (!reframe_pmesh_route(this->last_command_payload, new_dest, new_hop))
                    {
                        update_failure_status(FAILED_RF_TIMEOUT);
                        return FAILURE;
                    }
                    buf = this->last_command_payload.data();
                    length = this->last_command_payload.size();
                    if (write_to_client(buf, length) != SUCCESS)
                    {
                        update_failure_status(FAILED_NO_GW_RESPONSE);
                        return FAILURE;
                    }
                    continue;
                }
                this->print_and_log("All paths exhausted for DLP chunk\n");
                update_failure_status(FAILED_RF_TIMEOUT);
                return FAILURE;

            case DLMS_CONNECTION_FAILED:
                if (dlms_retry_reset)
                {
                    this->retry = 1;
                    dlms_retry_reset = 0;
                }
                if (this->retry == 3)
                {
                    update_failure_status(DLMS_FAILED);
                    return FAILURE;
                }
                if (!handle_connection_failed(request_id))
                {
                    update_failure_status(DLMS_FAILED);
                    return FAILURE;
                }
                continue;

            case PAGE_INDEX_MISMATCH:
                handle_page_index_mismatch(request_id);
                if (!resend_packet(buf, length, request_id))
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                continue;

            // ==================== MODIFIED DLMS_ERROR CASE ====================
            case DLMS_ERROR:
            {
                int16_t dlms_error_code = (this->client_rx_buffer[25] << 8) | this->client_rx_buffer[26];
                this->print_and_log("[⭕ DLMS_ERROR] [REQ_ID] = %d, [Code] = 0x%04X\n", request_id, dlms_error_code);

                // List of DLMS errors that qualify for a full restart
                uint16_t dlms_error_list[] = {0x0002, 0x0003, 0x0004, 0x0009, 0x000B, 0x000C,
                                              0x000E, 0x00FA, 0x00FD, 0x0100, 0x0102, 0x0104};

                bool error_in_list = false;
                for (uint16_t code : dlms_error_list)
                {
                    if (code == dlms_error_code)
                    {
                        error_in_list = true;
                        break;
                    }
                }

                if (!error_in_list)
                {
                    // ── Special case: error 296 means meter has no data for this range.
                    // Signal the caller to skip this chunk rather than abort everything.
                    if (dlms_error_code == 296)
                    {
                        this->print_and_log("[⚠️  DLMS_ERROR 296] No data for this range, RequestID=%d – signalling skip\n",
                                            request_id);
                        update_failure_status(DLMS_ERROR, dlms_error_code); // still record it in DB
                        return DLMS_ERROR_296_SKIP;                         // new sentinel (see below)
                    }

                    // Error code not in the retry list – update status and exit
                    update_failure_status(DLMS_ERROR, dlms_error_code);
                    return FAILURE;
                }

                this->print_and_log("[🔄 DLMS_ERROR RESTART] Retry %d/3, RequestID=%d\n",
                                    dlms_error_retry_count, request_id);
                // Error is eligible for retry – but only up to 3 attempts
                if (dlms_error_retry_count >= 3)
                {
                    this->print_and_log("[❌ DLMS_ERROR] Retry limit exceeded, RequestID=%d\n", request_id);
                    update_failure_status(DLMS_ERROR, dlms_error_code);
                    return FAILURE;
                }

                dlms_error_retry_count++;

                // Reset all chunk‑level flags to their initial values
                page_index = 1;
                poll_retry = 1;
                pmesh_retry = 1;
                invalid_resp = 0;
                once = true;
                dlms_retry_reset = 1;
                dlms_checksum_error_retry = 1;
                this->retry = 1;
                tx_page_index = 0;
                current_path_index = 0;

                // Resend the original chunk command (not a reframed one)
                if (write_to_client(original_command.data(), original_command.size()) != SUCCESS)
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }

                // Update buf and length so that any subsequent retries or path
                // switches work with the correct base payload
                buf = original_command.data();
                length = original_command.size();

                continue;
            }
                // ==================================================================

            case POLL_TIMEOUT:
                if (poll_retry < 3)
                {
                    poll_retry++;
                    if (!resend_packet(buf, length, request_id))
                    {
                        update_failure_status(FAILED_NO_GW_RESPONSE);
                        return FAILURE;
                    }
                    continue;
                }
                this->print_and_log("Poll timeout exhausted\n");
                if (!invalid_resp)
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    this->gatewayStatus = Status::DISCONNECTED;
                }
                update_failure_status(FAILED_COMMAND_IN_PROGRESS);
                return FAILURE;

            case SUCCES_NEXT_PAGE:
                tx_page_index++;
                this->retry = 1;
                poll_retry = 1;
                if (!handle_next_page(buf, length, request_id, DATA_TYPE_DLP, page_index))
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                continue;

            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
                invalid_resp = 1;
                this->need_to_validate_src_addr = true;
                continue;

            case DLMS_CHECKSUM_ERROR:
                dlms_checksum_error_retry++;
                recalculate_dlms_checksum(buf, length);
                if (write_to_client(buf, length) != SUCCESS)
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                if (dlms_checksum_error_retry > 3)
                {
                    update_failure_status(FAILED_DLMS_CHECKSUM_ERROR);
                    return FAILURE;
                }
                continue;

            default:
                break;
            }
        }
    }
    // Should never reach here
    update_failure_status(FAILED_RF_TIMEOUT);
    return FAILURE;
}

void Client::process_all_BHP(uint8_t *buf, size_t length, int request_id)
{
    this->print_and_log("%s start (req=%d)\n", __FUNCTION__, request_id);

    // ---- 1. Extract DLMS payload offset ----
    uint8_t hop_count = buf[12];
    size_t DLMS_START = (hop_count == 0 || hop_count == 1) ? 0x11 : 17 + ((hop_count - 1) * 4);

    if (length <= DLMS_START + 8)
    {
        this->print_and_log("BHP packet too short\n");
        this->Update_dlms_on_demand_request_status(request_id, FAILED_INVALID_REQUEST, 0);
        return;
    }

    // ---- Copy destination MAC address (4 bytes) from variable offset ----
    size_t dest_offset = (hop_count <= 1) ? 13 : 13 + ((hop_count - 1) * 4);
    memcpy(this->target_mac_address, "3CC1F601", 8);
    // dest_offset is always < DLMS_START, so we know it's within the buffer
    snprintf(this->target_mac_address + 8, 9, "%02X%02X%02X%02X",
             buf[dest_offset], buf[dest_offset + 1],
             buf[dest_offset + 2], buf[dest_offset + 3]);

    this->print_and_log("Target MAC address: %s\n", this->target_mac_address);

    // Save PMESH header
    std::vector<uint8_t> pmesh_header(buf, buf + DLMS_START);

    // ---- 2. Build and send meta-data command ----
    uint8_t meta_cmd_arr[] = {0x2B, 0x07, 0x00, 0x0E, 0x02, 0x01, 0x00, 0x43};
    std::vector<uint8_t> meta_cmd(meta_cmd_arr, meta_cmd_arr + sizeof(meta_cmd_arr));

    std::vector<uint8_t> meta_packet = pmesh_header;
    meta_packet.insert(meta_packet.end(), meta_cmd.begin(), meta_cmd.end());
    meta_packet[1] = static_cast<uint8_t>(meta_packet.size() - 1);

    int meta_ret = process_single_bhp_command(meta_packet.data(), meta_packet.size(), request_id);
    if (meta_ret != SUCCESS)
    {
        // status already updated by process_single_bhp_command
        this->print_and_log("Meta command failed\n");
        return;
    }

    // ---- 3. Parse current_entries from meta response ----
    uint32_t total_entries = this->current_entries;
    this->print_and_log("Total billing entries: %u\n", total_entries);

    if (total_entries == 0)
    {
        this->print_and_log("No billing records\n");
        this->Update_dlms_on_demand_request_status(request_id, SUCCESS_STATUS, 1);
        this->clear_profile_for_type(DATA_TYPE_BHP);
        return;
    }

    // ---- 4. Fetch all entries in chunks ----
    const uint8_t CHUNK_SIZE = 2;
    uint16_t start = 1;
    bool all_success = true;

    uint8_t profile_template[] = {0x2B, 0x0C, 0x00, 0x0E, 0x02, 0x00, 0x00,
                                  0x49, 0x00, 0x00, 0x43, 0x00};

    while (start < total_entries)
    {
        uint8_t chunk_count = (total_entries - start >= CHUNK_SIZE) ? CHUNK_SIZE
                                                                    : (total_entries - start);
        this->print_and_log("Fetching chunk: start=%u, count=%u\n", start, chunk_count);

        std::vector<uint8_t> cmd(profile_template, profile_template + sizeof(profile_template));
        cmd[8] = (start >> 8) & 0xFF;
        cmd[9] = start & 0xFF;
        cmd[11] = chunk_count;

        cmd[1] = static_cast<uint8_t>(cmd.size());
        uint8_t chk = 0;
        for (uint8_t b : cmd)
            chk += b;
        cmd.push_back(chk);

        std::vector<uint8_t> packet = pmesh_header;
        packet.insert(packet.end(), cmd.begin(), cmd.end());
        packet[1] = static_cast<uint8_t>(packet.size() - 1);

        int chunk_ret = process_single_bhp_command(packet.data(), packet.size(), request_id);
        if (chunk_ret != SUCCESS)
        {
            all_success = false;
            break;
        }
        start += chunk_count;
        tx_page_index = 0; // Reset page index for next chunk
    }

    // ---- 5. Finalise ----
    if (all_success)
    {
        this->print_and_log("All BHP chunks processed\n");
        this->Update_dlms_on_demand_request_status(request_id, SUCCESS_STATUS, 1);
        this->update_odm_db(DATA_TYPE_BHP);
        this->clear_profile_for_type(DATA_TYPE_BHP);
    }
    else
    {
        this->print_and_log("BHP request failed (status already updated)\n");
        // No need to update status again; process_single_bhp_command already did it.
    }
}

int Client::process_single_bhp_command(uint8_t *buf, size_t length, int request_id)
{
    this->print_and_log("%s start\n", __FUNCTION__);

    // Store the original command for clean restarts
    std::vector<uint8_t> original_command(buf, buf + length);

    // Helper to update failure status (only once per command)
    auto update_failure_status = [&](RequestStatus status, int16_t err_code = 0)
    {
        this->Update_dlms_on_demand_request_status(request_id, status, err_code);
        this->print_and_log("BHP command failed: status=%d, err_code=%d\n",
                            static_cast<int>(status), err_code);
    };

    // Local state – all resettable
    uint8_t page_index = 1;
    uint8_t poll_retry = 1;
    uint8_t pmesh_retry = 1;
    uint8_t once = true;
    uint8_t invalid_resp = 0;
    uint8_t dlms_retry_reset = 1;
    uint8_t dlms_checksum_error_retry = 1;
    uint8_t dlms_error_retry_count = 1; // NEW: restart counter
    this->retry = 1;
    int rxLen = 0, res = 0, ret = 0;
    uint8_t buffer[512] = {0};
    uint8_t current_path_index = 0;
    uint8_t max_paths = this->Path_count + 1;

    if (write_to_client(buf, length) != SUCCESS)
    {
        this->print_and_log("Failed to send BHP packet\n");
        update_failure_status(FAILED_NO_GW_RESPONSE);
        return FAILURE;
    }

    while (1)
    {
        if (this->gatewayStatus == Status::DISCONNECTED)
        {
            this->print_and_log("Gateway disconnected during BHP\n");
            update_failure_status(FAILED_NO_GW_RESPONSE);
            return FAILURE;
        }

        memset(buffer, 0, sizeof(buffer));
        rxLen = this->receive_data1(buffer, sizeof(buffer), this->endtime);
        int poll_timeout = 0;
        if (rxLen < 0)
            poll_timeout = 1;

        if (rxLen > 0 || poll_timeout)
        {
            if (poll_timeout)
            {
                ret = POLL_TIMEOUT;
            }
            else
            {
                res = this->validate_response_buffer(buf, buffer);
                ret = res;
                if (res == SUCCESS)
                    ret = this->client_received_data(buffer, rxLen);
            }
            client_get_time(this->DB_parameter.last_download_time, 2);

            switch (ret)
            {
            case SUCCESS:
                this->retry = 1;
                this->print_and_log("BHP command success\n");
                return SUCCESS;

            case DLMS_SUCCESS:
                if (!resend_packet(buf, length, request_id))
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                continue;

            case PMESH_ERROR:
                if (pmesh_retry == 3)
                {
                    update_failure_status(FAILED_PMESH_ERROR);
                    return FAILURE;
                }
                pmesh_retry++;
                if (!resend_packet(buf, length, request_id))
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                continue;

            case TIMEOUT_RECEIVED:
                if (this->retry < 3)
                {
                    if (once)
                        once = false;
                    this->retry++;
                    if (!resend_packet(buf, length, request_id))
                    {
                        update_failure_status(FAILED_NO_GW_RESPONSE);
                        return FAILURE;
                    }
                    this->need_to_validate_src_addr = true;
                    continue;
                }
                if ((current_path_index + 1) < max_paths)
                {
                    current_path_index++;
                    this->retry = 1;
                    std::vector<uint8_t> new_dest;
                    uint8_t new_hop = 0;
                    if (!get_dest_address_by_index(new_dest, new_hop, this->Paths, current_path_index))
                    {
                        update_failure_status(FAILED_RF_TIMEOUT);
                        return FAILURE;
                    }
                    if (!reframe_pmesh_route(this->last_command_payload, new_dest, new_hop))
                    {
                        update_failure_status(FAILED_RF_TIMEOUT);
                        return FAILURE;
                    }
                    buf = this->last_command_payload.data();
                    length = this->last_command_payload.size();
                    if (write_to_client(buf, length) != SUCCESS)
                    {
                        update_failure_status(FAILED_NO_GW_RESPONSE);
                        return FAILURE;
                    }
                    continue;
                }
                this->print_and_log("All paths exhausted for BHP command\n");
                update_failure_status(FAILED_RF_TIMEOUT);
                return FAILURE;

            case DLMS_CONNECTION_FAILED:
                if (dlms_retry_reset)
                {
                    this->retry = 1;
                    dlms_retry_reset = 0;
                }
                if (this->retry == 3)
                {
                    update_failure_status(DLMS_FAILED);
                    return FAILURE;
                }
                if (!handle_connection_failed(request_id))
                {
                    update_failure_status(DLMS_FAILED);
                    return FAILURE;
                }
                continue;

            case PAGE_INDEX_MISMATCH:
                handle_page_index_mismatch(request_id);
                if (!resend_packet(buf, length, request_id))
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                continue;

            // ==================== MODIFIED DLMS_ERROR CASE ====================
            case DLMS_ERROR:
            {
                int16_t dlms_error_code = (this->client_rx_buffer[25] << 8) | this->client_rx_buffer[26];
                this->print_and_log("[⭕ DLMS_ERROR] [REQ_ID] = %d, [Code] = 0x%04X\n",
                                    request_id, dlms_error_code);

                // Same retry-eligible error list as in the main ODM processor
                uint16_t dlms_error_list[] = {0x0002, 0x0003, 0x0004, 0x0009, 0x000B, 0x000C,
                                              0x000E, 0x00FA, 0x00FD, 0x0100, 0x0102, 0x0104};

                bool error_in_list = false;
                for (uint16_t code : dlms_error_list)
                {
                    if (code == dlms_error_code)
                    {
                        error_in_list = true;
                        break;
                    }
                }

                if (!error_in_list)
                {
                    // Not retryable – fail immediately
                    update_failure_status(DLMS_ERROR, dlms_error_code);
                    return FAILURE;
                }

                this->print_and_log("[🔄 DLMS_ERROR RESTART] Retry %d/3, RequestID=%d\n",
                                    dlms_error_retry_count, request_id);
                if (dlms_error_retry_count >= 3)
                {
                    this->print_and_log("[❌ DLMS_ERROR] Retry limit exceeded, RequestID=%d\n",
                                        request_id);
                    update_failure_status(DLMS_ERROR, dlms_error_code);
                    return FAILURE;
                }
                dlms_error_retry_count++;

                // Reset all local state to start the command fresh
                page_index = 1;
                poll_retry = 1;
                pmesh_retry = 1;
                invalid_resp = 0;
                once = true;
                dlms_retry_reset = 1;
                dlms_checksum_error_retry = 1;
                this->retry = 1;
                tx_page_index = 0;
                current_path_index = 0;

                // Resend the original (unmodified) command
                if (write_to_client(original_command.data(), original_command.size()) != SUCCESS)
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }

                // Update buf and length to the original for any later retries/path switches
                buf = original_command.data();
                length = original_command.size();

                continue;
            }
                // ==================================================================

            case POLL_TIMEOUT:
                if (poll_retry < 3)
                {
                    poll_retry++;
                    if (!resend_packet(buf, length, request_id))
                    {
                        update_failure_status(FAILED_NO_GW_RESPONSE);
                        return FAILURE;
                    }
                    continue;
                }
                this->print_and_log("Poll timeout exhausted\n");
                if (!invalid_resp)
                {
                    this->gatewayStatus = Status::DISCONNECTED;
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                }
                update_failure_status(FAILED_COMMAND_IN_PROGRESS);
                return FAILURE;

            case SUCCES_NEXT_PAGE:
                tx_page_index++;
                this->retry = 1;
                poll_retry = 1;
                if (!handle_next_page(buf, length, request_id, DATA_TYPE_BHP, page_index))
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                continue;

            case INVALID_RESPONSE:
            case COMMAND_IN_PROGRESS:
            case PUSH_DATA_RECEIVED:
                invalid_resp = 1;
                this->need_to_validate_src_addr = true;
                continue;

            case DLMS_CHECKSUM_ERROR:
                dlms_checksum_error_retry++;
                recalculate_dlms_checksum(buf, length);
                if (write_to_client(buf, length) != SUCCESS)
                {
                    update_failure_status(FAILED_NO_GW_RESPONSE);
                    return FAILURE;
                }
                if (dlms_checksum_error_retry > 3)
                {
                    update_failure_status(FAILED_DLMS_CHECKSUM_ERROR);
                    return FAILURE;
                }
                continue;

            default:
                // Unknown error
                continue;
            }
        }
    }
    // Should never reach here
    update_failure_status(FAILED_RF_TIMEOUT);
    return FAILURE;
}

//=====================================ACTIVATION TIMER IMPLEMENTATION START (26/06/26)=========================================//
// ---------- Lifecycle ----------
void Client::start_activation_timer_thread()
{
    if (activation_timer_running.exchange(true))
        return;

    // Optional: on startup, query DB for any upload_status=16 rows and
    // reschedule them based on firmware_activation_time_stamp column
    // (so pending activations survive restarts)

    activation_timer_thread =
        std::thread(&Client::activation_timer_loop, this);

    print_and_log("(%s) -> [ACTIVATION-TIMER] Thread started\n", gateway_id);
}

void Client::stop_activation_timer_thread()
{
    if (!activation_timer_running.exchange(false))
        return;

    activation_cv.notify_all();
    if (activation_timer_thread.joinable())
        activation_timer_thread.join();

    print_and_log("(%s) -> [ACTIVATION-TIMER] Thread stopped\n", gateway_id);
}

// ---------- Scheduling ----------
void Client::schedule_activation(int request_id)
{
    auto fire_time = std::chrono::steady_clock::now() + std::chrono::minutes(20);
    schedule_activation_at(request_id, fire_time);
}

void Client::schedule_activation_at(int request_id,
                                    std::chrono::steady_clock::time_point fire_time)
{
    {
        std::lock_guard<std::mutex> lk(activation_queue_mutex);
        activation_queue.push({request_id, fire_time});
    }
    activation_cv.notify_all(); // Wake the timer thread to recompute wait

    auto fire_secs = std::chrono::duration_cast<std::chrono::seconds>(
                         fire_time - std::chrono::steady_clock::now())
                         .count();
    print_and_log("(%s) -> [ACTIVATION-TIMER] Scheduled request_id=%d "
                  "to fire in %lld seconds\n",
                  gateway_id, request_id, (long long)fire_secs);
}

// ---------- Query for HES cycle guard ----------
bool Client::has_pending_activation()
{
    if (activation_in_progress.load())
        return true;
    // Check queue size under lock (cheap)
    std::lock_guard<std::mutex> lk(activation_queue_mutex);
    return !activation_queue.empty();
}

// ---------- Worker loop (slept via condition_variable) ----------
void Client::activation_timer_loop()
{
    using clk = std::chrono::steady_clock;

    while (activation_timer_running.load())
    {
        std::unique_lock<std::mutex> lk(activation_queue_mutex);

        // 1) No work → sleep until notified or stopped
        if (activation_queue.empty())
        {
            activation_cv.wait(lk, [this]
                               { return !activation_queue.empty() || !activation_timer_running.load(); });
            if (!activation_timer_running.load())
                break;
            continue;
        }

        // 2) Get earliest fire time
        auto fire_time = activation_queue.top().fire_time;
        auto now = clk::now();

        // 3) Sleep until fire time (or earlier if queue changes / stopped)
        if (fire_time > now)
        {
            activation_cv.wait_until(lk, fire_time, [this, fire_time]
                                     {
                if (!activation_timer_running.load()) return true;
                // Wake if a new earlier item was pushed
                return (!activation_queue.empty() && activation_queue.top().fire_time < fire_time); });
            if (!activation_timer_running.load())
                break;
            continue; // Re-check queue (may have new earlier item)
        }

        // 4) Fire time reached → pop and process
        int req_id = activation_queue.top().request_id;
        activation_queue.pop();
        lk.unlock(); // Release lock during DB I/O

        // ─── NEW: STALENESS CHECK ───────────────────────────────────────────
        // If the timer is more than 30 minutes overdue, skip activation.
        auto age = now - fire_time;
        if (age > std::chrono::minutes(30))
        {
            print_and_log("(%s) -> [TIMER] req_id=%d is overdue by %lld seconds (>30 min) — skipping activation\n",
                          gateway_id, req_id,
                          std::chrono::duration_cast<std::chrono::seconds>(age).count());

            // Update DB: mark as failed (use status 17 with error_code 1)
            dlms_meter_fuota_upload(req_id, GET_ACTIVATE_STS, 1); // error_code 1 = activation timeout
            // Also reset the activation flag if no other pending activations
            bool queue_empty = false;
            {
                std::lock_guard<std::mutex> ql(activation_queue_mutex);
                queue_empty = activation_queue.empty();
            }
            if (queue_empty)
            {
                Activation_flag = 0;
                Meter_Fuota_flag = 0;
                Update_fuota_status_flag(gateway_id, 0);
            }
            continue; // Skip to next timer
        }
        // ────────────────────────────────────────────────────────────────────

        // Mark in progress (used to block HES cycle)
        activation_in_progress.store(true);

        // 6) Skip if gateway is disconnected (don't try to activate)
        if (this->gatewayStatus == Status::DISCONNECTED)
        {
            print_and_log("(%s) -> [TIMER] Gateway disconnected, "
                          "deferring req_id=%d\n",
                          gateway_id, req_id);
            // Re-queue with 30s delay
            schedule_activation_at(req_id, clk::now() + std::chrono::seconds(30));
            activation_in_progress.store(false);
            return;
        }

        // 6b) ===== (added by Amith KN 27/06/26) =====
        // The main FUOTA state machine (Fuota::process_meter_fuota_queue)
        // and this timer thread both talk to the gateway over the SAME
        // socket (write_to_client()/receive_data_and_validate_response()).
        // Activation is the higher-priority operation here: if a meter
        // FUOTA request is mid-transaction, we don't defer the activation —
        // instead we raise activation_wants_comm so the main FUOTA loop
        // voluntarily yields the channel at its next state boundary (it
        // only ever holds the lock for one state's network I/O at a time,
        // see Fuota::process_meter_fuota_queue), and we wait here for that
        // hand-off. A generous overall bound still applies so this thread
        // can never block forever (e.g. on shutdown or a stuck FSM).
        activation_wants_comm.store(true);
        std::unique_lock<std::mutex> comm_lock(meter_comm_mutex, std::defer_lock);
        bool got_comm = false;
        {
            auto wait_deadline = clk::now() + std::chrono::seconds(60);
            while (activation_timer_running.load() && clk::now() < wait_deadline)
            {
                if (comm_lock.try_lock())
                {
                    got_comm = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        activation_wants_comm.store(false);

        if (!got_comm)
        {
            print_and_log("(%s) -> [TIMER] Gateway channel did not free up "
                          "within 60s, deferring req_id=%d\n",
                          gateway_id, req_id);
            schedule_activation_at(req_id, clk::now() + std::chrono::seconds(10));
            activation_in_progress.store(false);
            continue;
        }

        // 7) Process — this is the ONLY place activation fires
        print_and_log("(%s) -> [TIMER] Firing activation for req_id=%d\n",
                      gateway_id, req_id);
        int ret = process_one_activation(req_id);
        comm_lock.unlock(); // Release the comm channel as soon as we're done with it — hand it back to the FUOTA loop

        if (ret == ACTIVATION_FAILED)
        {
            // Retry in 5 minutes
            // print_and_log("(%s) -> [TIMER] req_id=%d failed, "
            //               "retrying in 5 minutes\n",
            //               gateway_id, req_id);
            // schedule_activation_at(req_id, clk::now() + std::chrono::minutes(5));
            print_and_log("(%s) -> [TIMER] req_id=%d Activationfailed\n",
                          gateway_id, req_id);
        }
        else if (ret == FAILURE)
        {
            // Row already gone or DB error — drop it, resync on next reconnect
            print_and_log("(%s) -> [TIMER] req_id=%d dropped (FAILURE)\n",
                          gateway_id, req_id);
        }
        else if (ret == POLL_TIMEOUT)
        {
            print_and_log("(%s) -> [TIMER] req_id=%d POLL_TIMEOUT(GATEWAY DISCONNECTED)\n",
                          gateway_id, req_id);
            return;
        }

        // Check if there are any activations still queued (excluding the one currently being processed)
        bool activation_queue_empty = false;
        {
            std::lock_guard<std::mutex> lock(this->activation_queue_mutex);
            activation_queue_empty = this->activation_queue.empty();
        }

        if (this->Activation_flag == 1 && activation_queue_empty)
        {
            this->print_and_log("(%s) -> No pending Meter FUOTA requests, proceeding to unsilence nodes.\n",
                                gateway_id);
            uint8_t buf[1024] = {0};
            int len = 0;

            this->Activation_flag = 0;
            this->Meter_Fuota_flag = 0;

            this->fuota->unsilence_all_nodes(buf, len, request_id);

            this->retry_pending_firmware_reads();
            this->Update_fuota_status_flag(gateway_id, 0);
        }
        activation_in_progress.store(false);
    }
}

void Client::retry_pending_firmware_reads()
{
    if (this->current_group_id.empty())
    {
        this->print_and_log("No group_id found in request_command, skipping firmware version reads\n");
        return;
    }

    char query_buf[512] = {0};
    snprintf(query_buf, sizeof(query_buf),
             "SELECT request_id, request_command, meter_mac_address "
             "FROM dlms_meter_fuota_upload "
             "WHERE gateway_id = '%s' AND group_id = '%s' AND upload_status = 17 AND error_code = 1;",
             gateway_id, this->current_group_id.c_str());

    if (execute_query(query_buf) != SUCCESS)
        return;

    MYSQL_RES *res = mysql_store_result(this->mysql);
    if (!res)
        return;

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res)) != nullptr)
    {
        if (!row[0] || !row[1] || !row[2])
            continue;

        int req_id = atoi(row[0]);
        std::string req_cmd = row[1];
        std::string meter_mac = row[2];

        this->print_and_log("Reading firmware for request %d, meter MAC %s\n",
                            req_id, meter_mac.c_str());

        this->ODMState = ClientODMState::METER_FIRMWARE_VERSION_READ;
        int ret = this->read_meter_firmware_version_and_update_db(req_cmd, meter_mac, req_id);

        if (ret == SUCCESS)
        {
            this->print_and_log("[FIRMWARE READ SUCCESS] for request %d\n", req_id);
            this->dlms_meter_fuota_upload(req_id, FUOTA_SUCCESS, 2);
        }
        else
        {
            if (this->gatewayStatus == Status::DISCONNECTED)
            {
                this->print_and_log("Gateway disconnected during firmware read for request %d, deferring retry\n", req_id);
                break; // Exit the loop to retry later when the gateway is connected
            }
            this->print_and_log("[FIRMWARE READ FAILED] for request %d\n", req_id);
            this->dlms_meter_fuota_upload(req_id, FUOTA_SUCCESS, 5);
            // Keep status 21 for later retry (optional)
        }
    }
    mysql_free_result(res);
}

int Client::process_one_activation(int request_id)
{
    // ===== (fixed by Amith KN 30/06/26) =====
    // request_id used to be dropped on the floor here — check_and_resume_
    // meter_fuota_activation() would then just grab whatever row happened
    // to be oldest in the DB instead of the specific request this timer
    // entry fired for. With ACTIVATION PHASE 2 staggering activation
    // timers per request by hop count, each timer entry must resolve to
    // its own request_id, not an arbitrary one.
    this->Activation_flag = 1;
    return this->check_and_resume_meter_fuota_activation(
        this->gateway_id, *this, request_id);
}

//=====================================ACTIVATION TIMER IMPLEMENTATION END=========================================//

int Client::read_meter_firmware_version_and_update_db(const std::string &request_command,
                                                      const std::string &meter_mac_address,
                                                      int request_id)
{
    this->print_and_log("%s start for req_id %d, meter MAC %s\n",
                        __FUNCTION__, request_id, meter_mac_address.c_str());

    // -------------------------------------------------------------------------
    // 1. Parse request_command: group_id:gateway_id:path_count:routes:data_type:...
    // -------------------------------------------------------------------------
    std::vector<std::string> parts = split(request_command, ':');
    if (parts.size() < 5)
    {
        this->print_and_log("[FW READ] Invalid request_command format (need >= 5 parts)\n");
        return FAILURE;
    }

    const std::string &gateway_id = parts[1];
    const std::string &routes = parts[3];

    // -------------------------------------------------------------------------
    // 2. Resolve destination address from route index 0
    // -------------------------------------------------------------------------
    std::vector<uint8_t> dest_addr;
    uint8_t hop_count = 0;
    if (!get_dest_address_by_index(dest_addr, hop_count, routes, 0))
    {
        this->print_and_log("[FW READ] Failed to get destination address from routes\n");
        return FAILURE;
    }

    // -------------------------------------------------------------------------
    // 3. Build PMesh header
    // -------------------------------------------------------------------------
    PMeshHeader header;
    header.start_byte = HES_START_BYTE;
    header.packet_type = MESH_DATA_QUERY;

    header.pan_id[0] = 0x00;
    header.pan_id[1] = 0x00;
    const std::string pan_suffix = gateway_id.substr(gateway_id.length() - 4, 4);
    Utility::convert_asc_hex_string_to_bytes(&header.pan_id[2],
                                             reinterpret_cast<const uint8_t *>(pan_suffix.c_str()), 2);

    const std::string src_suffix = gateway_id.substr(gateway_id.length() - 8, 8);
    Utility::convert_asc_hex_string_to_bytes(header.source_address,
                                             reinterpret_cast<const uint8_t *>(src_suffix.c_str()), 4);

    header.router_index = 0;
    header.hop_count = hop_count;
    header.dest_address = dest_addr;

    // -------------------------------------------------------------------------
    // 4. DLMS firmware-version read command (fixed payload)
    // -------------------------------------------------------------------------
    static constexpr uint8_t DLMS_FW_VER_CMD[] = {
        0x2B, 0x0D, 0x00, 0x0F, 0x00, 0x01, 0x02, 0x01,
        0x00, 0x00, 0x02, 0x00, 0xFF, 0x4C};
    std::vector<uint8_t> packet =
        build_odm_pmesh_packet(header, DLMS_FW_VER_CMD, sizeof(DLMS_FW_VER_CMD));

    // -------------------------------------------------------------------------
    // 5. Helper: send packet (centralises error logging)
    // -------------------------------------------------------------------------
    auto send_packet = [&](const char *context) -> bool
    {
        if (write_to_client(packet.data(), packet.size()) != SUCCESS)
        {
            this->print_and_log("[FW READ] write_to_client failed (%s), req_id %d\n",
                                context, request_id);
            return false;
        }
        return true;
    };

    // -------------------------------------------------------------------------
    // 6. Initial transmit
    // -------------------------------------------------------------------------
    set_recv_timeout_for_client(DLMS_PROFILE_TIMEOUT);
    this->poll_timeout = DLMS_PROFILE_TIMEOUT;
    if (!send_packet("initial send"))
        return FAILURE;

    // -------------------------------------------------------------------------
    // 7. Receive / retry loop
    // -------------------------------------------------------------------------
    static constexpr int MAX_RETRIES = 3;
    // static constexpr int MAX_INVALID_RESP = 10; // prevent infinite spin

    int poll_timeout_retries = 0;
    int timeout_recv_retries = 0;
    int pmesh_error_retries = 0;
    int invalid_resp_count = 0;

    uint8_t buffer[512];

    while (true)
    {
        memset(buffer, 0, sizeof(buffer));
        const ssize_t rx_len = this->receive_data1(buffer, sizeof(buffer), this->endtime);

        // ------------------------------------------------------------------
        // Classify raw receive result
        // ------------------------------------------------------------------
        int ret;

        if (rx_len < 0)
        {
            // Socket/poll-level timeout — no bytes at all
            ret = POLL_TIMEOUT;
            poll_timeout_retries++;
            this->print_and_log("[FW READ] Poll timeout (attempt %d/%d), req_id %d\n",
                                poll_timeout_retries, MAX_RETRIES, request_id);
        }
        else
        {
            ret = this->validate_response_buffer(packet.data(), buffer);
            if (ret == SUCCESS)
                ret = this->client_received_data(buffer, rx_len);
        }

        // ------------------------------------------------------------------
        // Dispatch on classified result
        // ------------------------------------------------------------------
        switch (ret)
        {
        // ── Happy path ────────────────────────────────────────────────
        case SUCCESS:
        {
            if (this->update_fw_version_to_db(this->fw_version,
                                              meter_mac_address,
                                              gateway_id) != SUCCESS)
            {
                this->print_and_log("[FW READ] DB update failed for meter %s\n",
                                    meter_mac_address.c_str());
                return FAILURE;
            }
            this->print_and_log("[FW READ] Version '%s' stored for meter %s, req_id %d\n",
                                this->fw_version.c_str(),
                                meter_mac_address.c_str(), request_id);
            return SUCCESS;
        }

        // ── Poll-level timeout (no bytes received) ────────────────────
        case POLL_TIMEOUT:
        {
            if (poll_timeout_retries >= MAX_RETRIES)
            {
                this->print_and_log("[FW READ] Poll timeout retry limit reached, req_id %d\n",
                                    request_id);
                if (!invalid_resp_count)
                {
                    this->print_and_log("[INFO] Marking gateway as DISCONNECTED due to PMESH_ERROR\n");
                    this->gatewayStatus = Status::DISCONNECTED;
                }
                return FAILURE;
            }
            this->print_and_log("[FW READ] Retransmitting after poll timeout (%d/%d)\n",
                                poll_timeout_retries, MAX_RETRIES);
            if (!send_packet("poll timeout retry"))
                return FAILURE;
            break;
        }

        // ── Application-level timeout frame ──────────────────────────
        case TIMEOUT_RECEIVED:
        {
            if (timeout_recv_retries >= MAX_RETRIES)
            {
                this->print_and_log("[FW READ] Timeout-received retry limit reached, req_id %d\n",
                                    request_id);
                return FAILURE;
            }
            ++timeout_recv_retries;
            this->print_and_log("[FW READ] Retransmitting after TIMEOUT_RECEIVED (%d/%d)\n",
                                timeout_recv_retries, MAX_RETRIES);
            if (!send_packet("timeout received retry"))
                return FAILURE;
            break;
        }

        // ── PMESH-layer error ─────────────────────────────────────────
        case PMESH_ERROR:
        {
            if (pmesh_error_retries >= MAX_RETRIES)
            {
                this->print_and_log("[FW READ] PMESH error retry limit reached, req_id %d\n",
                                    request_id);
                return FAILURE;
            }
            ++pmesh_error_retries;
            this->print_and_log("[FW READ] Retransmitting after PMESH_ERROR (%d/%d)\n",
                                pmesh_error_retries, MAX_RETRIES);
            if (!send_packet("pmesh error retry"))
                return FAILURE;
            break;
        }

        // ── Transient / in-progress — keep waiting ────────────────────
        case INVALID_RESPONSE:
        case PUSH_DATA_RECEIVED:
        case COMMAND_IN_PROGRESS:
        {
            ++invalid_resp_count;
            this->need_to_validate_src_addr = true;
            this->print_and_log("[FW READ] Waiting for valid response (%d), req_id %d\n",
                                invalid_resp_count, request_id);
            continue;
        }

        // ── Anything unexpected ───────────────────────────────────────
        default:
        {
            this->print_and_log("[FW READ] Unexpected return code %d, req_id %d\n",
                                ret, request_id);
            return FAILURE;
        }
        }
    }

    // Unreachable, but satisfies compilers that warn about falling off non-void
    return FAILURE;
}
//============================== RF FUOTA Helper To Cancel Meter FUOTA Requests ==============================
void Client::during_rfFuota_meterFuota_requestscancelled()
{
    this->print_and_log("RF FIRMWARE UPGRADE in progress... cancelling of Meter FUOTA queue.\n");

    // Cancel pending Meter FUOTA requests
    while (!this->Meter_FUOTA.empty())
    {
        this->print_and_log("⏹️ [METER FUOTA] 🔄 INTERRUPTING METER FUOTA | Processing CANCEL request\n");
        uint8_t request_id = 0;
        std::vector<uint8_t> cmd_bytes_copy = this->Meter_FUOTA.front();
        std::string cmd_str(cmd_bytes_copy.begin(), cmd_bytes_copy.end());
        this->print_and_log("⏹️ [METER FUOTA] 🔄 INTERRUPTING METER FUOTA | Original CMD: %s\n", cmd_str.c_str());
        std::vector<std::string> parts = split(cmd_str, ':');
        if (!parts.empty() && !parts[0].empty())
        {
            try
            {
                request_id = static_cast<uint8_t>(std::stoi(parts[0]));
                this->print_and_log("❌ Cancelling Meter FUOTA REQ_ID = %d\n", request_id);
            }
            catch (const std::exception &e)
            {
                this->print_and_log("❌ Invalid REQ_ID '%s' in Meter FUOTA cancellation: %s\n", parts[0].c_str(), e.what());
            }
        }
        this->dlms_meter_fuota_upload(request_id, REQUEST_CANCELLED, 4);
        this->Meter_FUOTA.pop();
    }
}
//============================== RF FUOTA ==============================

// ============================================================================
//  SESSION CHECKPOINT — implementations (added 13/07/26)
// ============================================================================

int64_t Client::now_epoch_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void Client::snapshot_activation_queue(
    std::vector<sc::ActivationItemSnapshot> &out) const
{
    out.clear();

    std::lock_guard<std::mutex> lock(this->activation_queue_mutex);
    auto qcopy = this->activation_queue;
    while (!qcopy.empty())
    {
        const auto &top = qcopy.top();
        sc::ActivationItemSnapshot a;
        a.request_id = top.request_id;

        auto now = std::chrono::steady_clock::now();
        auto delta_ms = std::chrono::duration_cast<std::chrono::milliseconds>(top.fire_time - now);
        a.scheduled_epoch_ms = std::max<int64_t>(0, delta_ms.count());
        out.push_back(a);
        qcopy.pop();
    }
}

void Client::restore_activation_queue(
    const std::vector<sc::ActivationItemSnapshot> &items)
{
    for (const auto &a : items)
    {
        int64_t delay_ms = std::max<int64_t>(0, a.scheduled_epoch_ms);
        ActivationTimer t;
        t.request_id = a.request_id;
        t.fire_time = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);
        this->activation_queue.push(t);
    }
    this->activation_cv.notify_all();
}

void Client::snapshot_to_checkpoint(sc::SessionCheckpoint &cp) const
{
    cp.schema_version = sc::SCHEMA_VERSION;
    std::memcpy(cp.gateway_id, this->gateway_id, 16);
    cp.saved_epoch_ms = now_epoch_ms();

    this->fuota->snapshot(cp.fuota);

    snapshot_activation_queue(cp.activation_queue);
    // ===== (added) capture not-yet-started requests still in Meter_FUOTA =====
    // Copy rather than drain: this must not disturb the live queue, since
    // on_disconnect() doesn't stop request processing outright, and a
    // process that isn't actually restarting should keep working off the
    // same in-memory queue untouched.
    cp.queued_requests.clear();
    {
        std::lock_guard<std::mutex> lock(this->queue_mutex);
        std::queue<std::vector<uint8_t>> tmp = this->Meter_FUOTA; // copy
        while (!tmp.empty())
        {
            const std::vector<uint8_t> &cmd_bytes = tmp.front();
            std::string cmd_str(cmd_bytes.begin(), cmd_bytes.end());
            std::vector<std::string> parts = this->split(cmd_str, ':');

            sc::QueuedRequestSnapshot q;
            q.request_id = -1;
            if (!parts.empty() && !parts[0].empty())
            {
                try
                {
                    q.request_id = std::stoi(parts[0]);
                }
                catch (const std::exception &e)
                {
                    // Malformed/legacy request_command (e.g. a bad DB row from
                    // check_for_meter_fuota_resume) must not crash the process
                    // via an uncaught exception during disconnect snapshotting.
                    //
                    // print_and_log() isn't const-qualified, and this method
                    // is; const_cast is safe here since logging doesn't
                    // mutate any observable state of *this. Prefer marking
                    // print_and_log() const in BaseLogger instead if that's
                    // practical (same reasoning as split()/bytes_to_hex_string()
                    // above, which already are const).
                    const_cast<Client *>(this)->print_and_log(
                        "[%s] [WARN] Failed to parse request_id from queued FUOTA command '%s': %s\n",
                        this->gateway_id, cmd_str.c_str(), e.what());
                    q.request_id = -1;
                }
            }
            q.cmd_hex = this->bytes_to_hex_string(cmd_bytes.data(), cmd_bytes.size()); // preserve exact raw bytes
            cp.queued_requests.push_back(q);

            tmp.pop();
        }
    }
}

bool Client::restore_from_checkpoint(const sc::SessionCheckpoint &cp)
{
    // Restore FUOTA

    if (!this->fuota->restore(cp.fuota))
    {
        this->print_and_log("[RESTORE] Fuota::restore failed — fresh start\n");
        return false;
    }

    // Restore activation queue
    {
        std::lock_guard<std::mutex> ql(this->activation_queue_mutex);
        restore_activation_queue(cp.activation_queue);
    }

    // ===== (added) rebuild Meter_FUOTA from checkpoint, preserving order =====
    {
        std::lock_guard<std::mutex> lock(this->queue_mutex);
        // Fresh start assumption: Meter_FUOTA should be empty here already
        // (process just restarted / object just constructed). If this ever
        // runs on a live queue, clear it first so entries aren't duplicated.
        while (!this->Meter_FUOTA.empty())
            this->Meter_FUOTA.pop();

        for (const auto &q : cp.queued_requests)
        {
            std::vector<uint8_t> cmd_bytes;
            this->hex_to_bytes(q.cmd_hex, cmd_bytes); // inverse of bytes_to_hex_string above
            this->Meter_FUOTA.push(cmd_bytes);
        }
    }
    return true;
}

void Client::on_disconnect()
{
    // De-dupe: if we're already tearing down, skip.
    bool expected = false;
    if (!this->restore_done_.compare_exchange_strong(expected, true))
    {
        this->print_and_log("[%s] on_disconnect already consumed — skip\n",
                            this->gateway_id);
        return;
    }
    // restore_done_ is now true, blocking a second on_reconnect().

    this->print_and_log("[%s] disconnect — snapshotting state\n", this->gateway_id);

    sc::SessionCheckpoint cp;
    // NOTE: no lock here. snapshot_to_checkpoint() -> snapshot_activation_queue()
    // already takes activation_queue_mutex itself; locking it here too was a
    // self-deadlock (std::mutex is non-recursive), which is why disconnect
    // handling used to hang right after the FUOTA checkpoint table printed.
    this->snapshot_to_checkpoint(cp);
    this->stale_window_ms_ = cp.stale_window_ms;

    // MySqlDatabase methods are reachable through `this` (same way
    // unregister_client() at line 94-98 reaches update_dlms_mqtt_info()).
    //
    // Ordering matters: the JSON checkpoint (each request's real state,
    // including requests 3-5 still sitting unstarted in Meter_FUOTA) must
    // land on disk BEFORE any DB row gets overwritten with
    // GATEWAY_DISCONNECTED below. A crash between these two steps then
    // leaves a valid checkpoint with a stale DB status (recoverable on
    // reconnect), rather than a DB marked disconnected with no checkpoint
    // to resume from (unrecoverable).
    if (this->save_gateway_session(this->gateway_id, cp) != 0)
    {
        this->print_and_log("[%s] save_gateway_session FAILED — state will "
                            "be lost on reconnect\n",
                            this->gateway_id);
    }
    else
    {
        this->print_and_log("[%s] session checkpoint saved\n", this->gateway_id);
    }

    // ===== (added) mark every request_id the checkpoint knows about as
    // GATEWAY_DISCONNECTED in the DB, now that their real state is safely
    // captured on disk above. Covers: the in-flight meter request, requests
    // queued for Phase-2 activation (finished CRC, not yet activated),
    // requests already scheduled on the activation timer, and requests still
    // unstarted in Meter_FUOTA at disconnect time (e.g. req 3-5 of a 5-request
    // batch if disconnect hit mid-request-2).
    std::vector<int> affected_request_ids;

    if (cp.fuota.meter_active && cp.fuota.meter_request_id != -1)
        affected_request_ids.push_back(cp.fuota.meter_request_id);

    for (const auto &pending : cp.fuota.pending_activations)
        affected_request_ids.push_back(pending.request_id);

    for (const auto &scheduled : cp.activation_queue)
        affected_request_ids.push_back(scheduled.request_id);

    for (const auto &queued : cp.queued_requests)
        if (queued.request_id != -1)
            affected_request_ids.push_back(queued.request_id);

    std::sort(affected_request_ids.begin(), affected_request_ids.end());
    affected_request_ids.erase(std::unique(affected_request_ids.begin(), affected_request_ids.end()),
                               affected_request_ids.end());

    for (int req_id : affected_request_ids)
    {
        this->dlms_meter_fuota_upload(req_id, GATEWAY_DISCONNECTED, 1);
        this->print_and_log("[%s] req_id=%d marked GATEWAY_DISCONNECTED\n", this->gateway_id, req_id);
    }
}

void Client::on_reconnect()
{
    // Guard against double-restore on a flapping link.
    {
        std::lock_guard<std::mutex> rl(this->restore_mutex_);
        if (this->restore_done_.load())
        {
            this->print_and_log("[%s] on_reconnect already consumed — skip\n",
                                this->gateway_id);
            return;
        }
        this->restore_done_.store(true);
    }

    this->print_and_log("[%s] reconnect — attempting checkpoint restore\n",
                        this->gateway_id);

    sc::SessionCheckpoint cp;
    int rc = this->load_gateway_session(this->gateway_id, cp);
    if (rc == 1)
    {
        this->print_and_log("[%s] no saved checkpoint — fresh start\n",
                            this->gateway_id);
        this->restore_done_.store(false);
        return;
    }
    if (rc < 0)
    {
        this->print_and_log("[%s] load_gateway_session FAILED — fresh start\n",
                            this->gateway_id);
        this->restore_done_.store(false);
        return;
    }

    if (!this->restore_from_checkpoint(cp))
    {
        this->clear_gateway_session(this->gateway_id);
        this->restore_done_.store(false);
        return;
    }

    // ===== (added) re-affirm DB status for every restored request_id =====
    // Undoes the blanket GATEWAY_DISCONNECTED written in on_disconnect() by
    // writing back each request's ACTUAL resumed state, so a future DB-driven
    // scan (check_for_meter_fuota_resume / map_status_to_state) sees where
    // the request really left off rather than "disconnected".

    // In-flight request (e.g. req 2) -> its real in-progress state.
    if (cp.fuota.meter_active && cp.fuota.meter_request_id != -1)
    {
        this->dlms_meter_fuota_upload(cp.fuota.meter_request_id,
                                      cp.fuota.meter_state, 1);
        this->print_and_log("[%s] req_id=%d DB status restored to state %d after reconnect\n",
                            this->gateway_id, cp.fuota.meter_request_id, cp.fuota.meter_state);
    }

    // Requests that had finished CRC and were queued for Phase-2 activation.
    for (const auto &pending : cp.fuota.pending_activations)
    {
        this->dlms_meter_fuota_upload(pending.request_id, FUOTA_STATE::ACTIVATE_NEW_FWIMAGE, 1);
        this->print_and_log("[%s] req_id=%d DB status restored to ACTIVATE_NEW_FWIMAGE after reconnect\n",
                            this->gateway_id, pending.request_id);
    }

    // Requests already scheduled on the activation timer.
    for (const auto &scheduled : cp.activation_queue)
    {
        this->dlms_meter_fuota_upload(scheduled.request_id, WAITING_OF_ACTIVATE_STS, 1);
        this->print_and_log("[%s] req_id=%d DB status restored to WAITING_OF_ACTIVATE_STS after reconnect\n",
                            this->gateway_id, scheduled.request_id);
    }

    // Requests that hadn't started yet (e.g. req 3-5) -> status 5 (not
    // started), matching check_for_meter_fuota_resume's own
    // upload_status IN (5, ...) so they're picked up correctly.
    for (const auto &queued : cp.queued_requests)
    {
        if (queued.request_id == -1)
            continue;
        this->dlms_meter_fuota_upload(queued.request_id, 5, 1);
        this->print_and_log("[%s] req_id=%d DB status restored to 5 (not started) after reconnect\n",
                            this->gateway_id, queued.request_id);
    }

    this->print_and_log("[RESTORE] ok\n");

    // Consumed — clear so the next disconnect can save a new one.
    this->clear_gateway_session(this->gateway_id);
    this->restore_done_.store(false);
}

void Client::request_stop()
{
    stop_requested_ = true;
    /* wakes a thread blocked in poll(): shutdown() makes pfd[0] readable,
     * recv() returns 0, normal disconnect path runs */
    if (get_client_socket() >= 0)
        shutdown(get_client_socket(), SHUT_RDWR);
    /* also poke the mqtt eventfd in case the thread is only watching pfd[1] */
    if (get_mqtt_socket() >= 0)
        eventfd_write(get_mqtt_socket(), 1);
}

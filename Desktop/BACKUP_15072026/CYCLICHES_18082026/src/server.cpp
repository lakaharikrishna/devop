#include "../inc/server.h"

#include "../inc/client.h"

/* [GRACEFUL-SHUTDOWN] set by signalHandler() in main.cpp on SIGINT/SIGTERM.
 * The handler ONLY sets this flag (async-signal-safe); all real shutdown work
 * happens in normal thread context in accept_and_dispatch() below. */
extern volatile sig_atomic_t g_shutdown;

std::mutex Server::clients_mutex;
std::map<std::array<char, 16>, Client *> Server::g_clients;

Server::Server()
{
    std::cout << "Server constructor called" << std::endl;

    mosquitto_lib_init();
    mysql_library_init(0, nullptr, nullptr);

    try
    {
        this->server_port = Utility::readConfig<int>("HES.port");
    }
    catch (const std::exception &e)
    {
        /* [FIX] previously only logged and continued — but server_port is
         * uninitialized here, so the server would bind to a garbage port.
         * Fail loudly instead. */
        std::cout << "Config error: " << e.what() << std::endl;
        exit(EXIT_FAILURE);
    }

    this->server_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (this->server_socket == -1)
    {
        std::cout << "Socket creation error" << std::endl;
        exit(EXIT_FAILURE);
    }

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(this->server_port);

    int yes = 1;
    if (setsockopt(this->server_socket, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0)
    {
        std::cout << "setsockopt failed" << std::endl;
        close(this->server_socket);
        exit(EXIT_FAILURE);
    }

    if (bind(this->server_socket, (sockaddr *)&server_addr, sizeof(server_addr)) < 0)
    {
        std::cout << "Failed to bind" << std::endl;
        close(this->server_socket);
        exit(EXIT_FAILURE);
    }

    if (listen(this->server_socket, 256) < 0)
    {
        std::cout << "Listen failed" << std::endl;
        close(this->server_socket);
        exit(EXIT_FAILURE);
    }

    std::cout << "Server is listening on port: " << this->server_port << std::endl;
}

Server::~Server()
{
    std::cout << "Server destructor called" << std::endl;

    /* [FIX] listen socket was never closed on destruction */
    if (this->server_socket >= 0)
        close(this->server_socket);

    mosquitto_lib_cleanup();
    mysql_library_end();
}

bool Server::configure_socket_options(int socket_fd)
{
    int flag = 1;
    int keepcnt = 10;
    int keepidle = 20;
    int keepintvl = 10;

    if (setsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE, &flag, sizeof(flag)) < 0)
    {
        std::cout << "Failed to set keepalive" << std::endl;
        return false;
    }

    if (setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag)) < 0)
    {
        std::cout << "Failed to set nodelay" << std::endl;
        return false;
    }

    if (setsockopt(socket_fd, IPPROTO_TCP, TCP_QUICKACK, &flag, sizeof(flag)) < 0)
    {
        std::cout << "Failed to set quickack" << std::endl;
        return false;
    }

    if (setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt)) < 0)
    {
        std::cout << "Failed to set keepcount" << std::endl;
        return false;
    }

    if (setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle)) < 0)
    {
        std::cout << "Failed to set keepidle" << std::endl;
        return false;
    }

    if (setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl)) < 0)
    {
        std::cout << "Failed to set keepintvl" << std::endl;
        return false;
    }

    return true;
}

void Server::accept_and_dispatch(void)
{
    std::cout << __FUNCTION__ << " start" << std::endl;

    /* [GRACEFUL-SHUTDOWN] was `while (true)`. When SIGTERM/SIGINT arrives:
     *   1. signalHandler sets g_shutdown,
     *   2. the signal interrupts the blocking accept() below (sa_flags = 0,
     *      i.e. no SA_RESTART, so accept returns -1/EINTR),
     *   3. the EINTR branch continues, this condition sees g_shutdown != 0,
     *      the loop exits and shutdown_all_clients() runs. */
    while (!g_shutdown)
    {
        /* [FIX] client_size is an IN/OUT parameter of accept(): the kernel
         * writes the actual peer-address length back into it. It was set once
         * outside the loop, so from the 2nd client onward accept() received a
         * stale value. Reset it before every accept(). */
        socklen_t client_size = sizeof(client_addr);

        std::cout << "Waiting for client connection..." << std::endl;
        int client_sock_fd = accept(this->server_socket, (sockaddr *)&client_addr, &client_size);

        if (client_sock_fd < 0)
        {

            std::cout << "Accept failed: " << strerror(errno) << std::endl;

            /* process/system fd limit reached — this is persistent, so a bare
             * `continue` would busy-spin printing errors at 100% CPU. Free fds
             * held by finished client threads and back off before retrying. */
            if (errno == EMFILE || errno == ENFILE)
            {
                reap_finished_threads();
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            continue;
        }

        std::cout << "Client connected" << std::endl;
        std::cout << "Client fd after accept: " << client_sock_fd << std::endl;

        if (!configure_socket_options(client_sock_fd))
        {
            close(client_sock_fd);
            continue;
        }

        /* [FIX] eventfd was created BEFORE accept(), so every failed accept
         * iteration leaked one fd (Client object destroyed, eventfd never
         * closed). Now created only after the connection is fully validated,
         * and its return value is checked. */
        int mqtt_socket = eventfd(0, EFD_NONBLOCK);
        if (mqtt_socket < 0)
        {
            std::cout << "eventfd failed: " << strerror(errno) << std::endl;
            close(client_sock_fd);
            continue;
        }

        /* [GRACEFUL-SHUTDOWN] make_shared instead of make_unique: ownership is
         * shared between the client thread and the threads_ registry.
         * (The old `if (!client)` null-check was removed — make_unique/
         * make_shared never return null, they throw std::bad_alloc.) */
        auto client = std::make_shared<Client>();
        client->set_client_socket(client_sock_fd);
        client->set_mqtt_socket(mqtt_socket);

        /* [GRACEFUL-SHUTDOWN] clean out entries of threads that already ended,
         * so threads_ doesn't grow unbounded on a long-running server. */
        reap_finished_threads();

        /* [GRACEFUL-SHUTDOWN] was: std::thread(handle_client, std::move(client)).detach();
         * Detached threads can't be joined, so shutdown could never wait for
         * on_disconnect() to finish. Track the thread + client instead. */
        {
            std::lock_guard<std::mutex> lk(threads_mutex);
            threads_.emplace_back(std::thread(handle_client, client), client);
        }
    }

    /* ------------------------------------------------------------------------
     * [GRACEFUL-SHUTDOWN] only reachable when g_shutdown was set (user stopped
     * HES). Sequence guarantees every gateway's session checkpoint is written
     * BEFORE main() returns:
     *   nudge all clients -> each thread runs its normal teardown incl.
     *   on_disconnect() -> join all threads -> return to main().
     * ------------------------------------------------------------------------ */
    std::cout << "Shutdown requested (signal " << (int)g_shutdown
              << "), stopping clients..." << std::endl;

    shutdown_all_clients();

    std::cout << __FUNCTION__ << " end — all clients checkpointed" << std::endl;
}

/* [GRACEFUL-SHUTDOWN] join + erase registry entries whose thread has finished.
 * Called from the accept loop (housekeeping) and on EMFILE (to free fds).
 * join() here never blocks noticeably: is_finished() is only true after
 * handle_client's last statement. */
void Server::reap_finished_threads()
{
    std::lock_guard<std::mutex> lk(threads_mutex);

    for (auto it = threads_.begin(); it != threads_.end();)
    {
        if (it->second->is_finished())
        {
            it->first.join();
            it = threads_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

/* [GRACEFUL-SHUTDOWN] two-phase stop of all client threads.
 * Runs in the MAIN thread (normal context) — never from the signal handler,
 * where the mutex locks and MySQL calls below would be undefined behavior. */
void Server::shutdown_all_clients()
{
    /* Phase 1 — nudge: Client::request_stop() sets the client's atomic stop
     * flag and calls shutdown() on its gateway socket. A thread blocked in
     * poll() wakes immediately (POLLIN/POLLHUP -> recv() == 0), leaves its
     * while-loop, and runs its NORMAL teardown path — queue drains and
     * on_disconnect() — in its own thread, where mutexes/MySQL are safe. */
    {
        std::lock_guard<std::mutex> lk(threads_mutex);
        for (auto &entry : threads_)
            entry.second->request_stop();
    }

    /* Phase 2 — wait: join() blocks until each thread has completed its
     * teardown, i.e. until every session checkpoint is on disk / in DB.
     * threads_mutex is deliberately NOT held while joining: exiting threads
     * may still need clients_mutex/threads_mutex on their way out, and
     * holding it here could deadlock. */
    for (auto &entry : threads_)
    {
        if (entry.first.joinable())
            entry.first.join();
    }

    std::lock_guard<std::mutex> lk(threads_mutex);
    threads_.clear();
}

/* [GRACEFUL-SHUTDOWN] parameter was std::unique_ptr<Client> (thread had sole
 * ownership); now shared_ptr so the threads_ registry can reach the client
 * for request_stop()/is_finished() while this thread runs. */
void Server::handle_client(std::shared_ptr<Client> client)
{
    client->pfd[0].fd = client->get_client_socket();
    client->pfd[0].events = POLLIN;

    client->pfd[1].fd = client->get_mqtt_socket();
    client->pfd[1].events = POLLIN;

    client->set_recv_timeout_for_client(DLMS_PROFILE_TIMEOUT);

    /* [GRACEFUL-SHUTDOWN] added `&& !client->stop_requested()`: if this thread
     * was busy processing (not blocked in poll) when request_stop() was
     * called, it still exits on the next loop iteration. */
    while (client->gatewayStatus == Status::CONNECTED && !client->stop_requested())
    {
        int pollret = 0;

        if (client->duplicate_gateway == true)
        {
            client->print_and_log("Duplicate gateway ID socket: %s\n", client->gateway_id);
            client->gatewayStatus = Status::DISCONNECTED;
            continue;
        }

        if (client->polltimeout <= 0)
        {
            client->set_poll_timeout(15);
        }

        pollret = poll(client->pfd, 2, client->polltimeout);

        if (pollret == 0)
        {
            client->poll_timeout_handler();
            client->polltimeout = 0; // Reset poll timeout after handling
        }
        else if (pollret > 0)
        {
            /* [FIX] was `revents & POLLIN` only. A peer hangup or socket error
             * can be reported as POLLHUP/POLLERR WITHOUT POLLIN — that event
             * matched neither branch, so the loop spun on poll() until the
             * timeout instead of detecting the disconnect immediately. Routing
             * it into receive_data_and_validate_response() lets its recv()
             * see the 0/-1 and run the normal disconnect handling. */
            if (client->pfd[0].revents & (POLLIN | POLLHUP | POLLERR))
            {
                client->receive_data_and_validate_response();
            }
            else if (client->pfd[1].revents & POLLIN)
            {
                if (client->Failed_Req_flag)
                {
                    client->process_failed_requests();
                    client->Failed_Req_flag = 0; // Reset failed request flag after processing
                    continue;                    // Skip processing on-demand requests if there are failed requests to handle
                }
                client->process_ondemand_request();
            }
        }
        else
        {
            /* [FIX] poll() returning -1/EINTR just means a signal arrived —
             * it is NOT a socket error and must not disconnect the gateway. */
            if (errno == EINTR)
                continue;

            client->print_and_log("poll error: %d gateway_id: %s\n", errno, client->gateway_id);
            client->gatewayStatus = Status::DISCONNECTED;
            continue;
        }
    }

    /* ========================================================================
     * [FIX] duplicate-gateway early exit.
     * This Client object never owned the session — the ORIGINAL client with
     * the same gateway_id is still connected and running. Falling through to
     * the queue drains + on_disconnect() below would:
     *   - snapshot this half-initialized duplicate and OVERWRITE the live
     *     session's checkpoint file under the same gateway_id, and
     *   - mark the live session's request_ids GATEWAY_DISCONNECTED in the DB
     *     while it is still transferring.
     * So the duplicate exits without touching any shared state. Its fds are
     * released via the Client destructor when the shared_ptr drops.
     * ======================================================================== */
    if (client->duplicate_gateway)
    {
        client->mark_finished(); /* [GRACEFUL-SHUTDOWN] lets reap/join collect this thread */
        return;
    }

    while (true)
    {
        std::vector<uint8_t> cmd_copy;
        {
            std::lock_guard<std::mutex> lock(client->queue_mutex);
            if (client->ODM.empty())
                break;
            // Copy the front element and pop while holding the lock
            cmd_copy = client->ODM.front();
            client->ODM.pop();
        }

        // Convert the vector of bytes into a std::string for easier processing and parsing
        std::string cmd_str(cmd_copy.begin(), cmd_copy.end());
        // Split the converted command string by ':' delimiter into individual parts/fields
        std::vector<std::string> parts = client->split(cmd_str, ':');
        // Initialize request_id to invalid/default value
        int request_id = -1;

        // If the parts vector is non-empty and first part is not empty, convert first part to integer request ID
        if (parts.size() > 0 && !parts[0].empty())
            request_id = std::stoi(parts[0]);

        client->Update_dlms_on_demand_request_status(request_id, GW_DISCONNECTED, 0);
        if (client->ODM.empty())
            client->Update_odm_fuota_status_flag(client->gateway_id, 0, 0);
    }

    // mqtt queue of RF FUOTA
    while (true)
    {
        char buffer[512] = {0};
        std::vector<uint8_t> cmd_copy;
        {
            std::lock_guard<std::mutex> lock(client->queue_mutex);
            if (client->RF_ONDEMANDQUEUE.empty())
                break;
            // Copy the front element and pop while holding the lock
            cmd_copy = client->RF_ONDEMANDQUEUE.front();
            client->RF_ONDEMANDQUEUE.pop();
        }

        // Convert the vector of bytes into a std::string for easier processing and parsing
        std::string cmd_str(cmd_copy.begin(), cmd_copy.end());
        // Split the converted command string by ':' delimiter into individual parts/fields
        std::vector<std::string> parts = client->split(cmd_str, ':');
        // Initialize request_id to invalid/default value
        int request_id = -1;

        // If the parts vector is non-empty and first part is not empty, convert first part to integer request ID
        if (parts.size() > 0 && !parts[0].empty())
            request_id = std::stoi(parts[0]);
        client->update_ondemand_RF_Fuota_upload_status(buffer, request_id, 23, 3, false);
        client->Update_fuota_status_flag(client->gateway_id, 0);
        client->FUOTA_flag = 0; // To disable fuota mode
        /*.....................To disable fuota synchronization..............*/
        client->update_fuota_upload_sync_status(buffer, (unsigned char *)client->gateway_id);
    }

    // resume fuota queue processing
    while (true)
    {
        char buffer[512] = {0};
        std::vector<uint8_t> cmd_copy;
        {
            std::lock_guard<std::mutex> lock(client->queue_mutex);
            if (client->RF_RESUMEQUEUE.empty())
                break;
            // Copy the front element and pop while holding the lock
            cmd_copy = client->RF_RESUMEQUEUE.front();
            client->RF_RESUMEQUEUE.pop();
        }

        // Convert the vector of bytes into a std::string for easier processing and parsing
        std::string cmd_str(cmd_copy.begin(), cmd_copy.end());
        // Split the converted command string by ':' delimiter into individual parts/fields
        std::vector<std::string> parts = client->split(cmd_str, ':');
        // Initialize request_id to invalid/default value
        int request_id = -1;

        // If the parts vector is non-empty and first part is not empty, convert first part to integer request ID
        if (parts.size() > 0 && !parts[0].empty())
            request_id = std::stoi(parts[0]);
        client->update_ondemand_RF_Fuota_upload_status(buffer, request_id, 23, 3, false);
        client->Update_fuota_status_flag(client->gateway_id, 0);
        client->FUOTA_flag = 0; // To disable fuota mode
        /*.....................To disable fuota synchronization..............*/
        client->update_fuota_upload_sync_status(buffer, (unsigned char *)client->gateway_id);
    }

    client->on_disconnect();
    client->unregister_client(client->gateway_id, client.get()); // Delete gateway info from Server::g_clients

    /* [GRACEFUL-SHUTDOWN] must be the LAST statement: signals reap_finished_
     * threads()/shutdown_all_clients() that this thread is safe to join and
     * its registry entry can be erased. Set any earlier and the thread could
     * be reaped while on_disconnect() is still writing the checkpoint. */
    client->mark_finished();
}

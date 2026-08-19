#ifndef __SERVER_H__
#define __SERVER_H__

#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#ifndef _WIN32
#include <dirent.h>
#include <execinfo.h>
#endif
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <mysql/mysql.h>
#include <netinet/tcp.h>
#ifndef _WIN32
#include <poll.h>
#endif
#include <queue>
#include <sstream>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#ifdef _WIN32
#include "posix_compat.h"
#else
#include <unistd.h>
#endif
#include <unordered_map>
#include <utility> /* [GRACEFUL-SHUTDOWN] for std::pair used in threads_ registry */
#include <vector>

#include "client.h"
#include "utility.h"

class Client;
class MQTTClient;
class MySqlDatabase;
class BaseLogger;

class Server
{
 private:
    int server_socket, server_port;
    sockaddr_in server_addr, client_addr;

    /* ============================================================================
     * [GRACEFUL-SHUTDOWN] Client thread registry
     * ----------------------------------------------------------------------------
     * WHY: client threads were previously detached (std::thread(...).detach()).
     * A detached thread cannot be waited on, so on SIGTERM/SIGINT main() would
     * return while client threads were still running — the process died mid-way
     * through DB writes and on_disconnect() never ran for connected gateways.
     *
     * NOW: every client thread is stored here together with a shared_ptr to its
     * Client object. On shutdown we can:
     *   1. call request_stop() on each Client (wakes its poll() loop), and
     *   2. join() each thread — which guarantees on_disconnect() has finished
     *      writing the session checkpoint before the process exits.
     *
     * shared_ptr (not unique_ptr) because both the thread AND this registry
     * need to reach the Client object at the same time.
     * ============================================================================ */
    std::mutex threads_mutex; // guards threads_
    std::vector<std::pair<std::thread, std::shared_ptr<Client>>> threads_;

    /* [GRACEFUL-SHUTDOWN] joins + removes entries whose thread has already
     * finished (Client::is_finished() == true) so threads_ stays bounded on a
     * long-running server and their fds are released. */
    void reap_finished_threads();

    /* [GRACEFUL-SHUTDOWN] called once when accept loop exits on g_shutdown:
     * nudges every client, then joins every thread. Process cannot proceed to
     * exit until every client's on_disconnect() checkpoint is complete. */
    void shutdown_all_clients();

 public:
    Server();
    ~Server();

    static std::mutex clients_mutex;
    static std::map<std::array<char, 16>, Client *> g_clients;

    void accept_and_dispatch(void);
    bool configure_socket_options(int socket_fd);

    /* [GRACEFUL-SHUTDOWN] signature changed: unique_ptr -> shared_ptr, because
     * ownership is now shared between the client thread and the threads_
     * registry (see above). */
    static void handle_client(std::shared_ptr<Client> client);
};

#endif // __SERVER_H__

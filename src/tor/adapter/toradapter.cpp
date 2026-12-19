/* Copyright (c) 2009-2010 Satoshi Nakamoto
   Copyright (c) 2009-2012 The Bitcoin developers
   Copyright (c) 2013-2014 The Razor developers
*/
/* See LICENSE for licensing information */

#include "toradapter.h"
#include "util.h"

#include <boost/filesystem.hpp>
#include <boost/thread/thread.hpp>
#include <boost/thread/mutex.hpp>
#include <boost/thread/lock_types.hpp>
#include <boost/thread/condition_variable.hpp>

#include <string>
#include <cstring>

#ifdef WIN32
#include <winsock2.h>
#else
#include <unistd.h>
#endif

extern "C" {
#include "feature/tor_api.h"
}

// Tor runs in its own thread with a libevent base that has no locking, so
// it can't be told to stop by calling into it from another thread. Instead
// it is started with an owning controller socket: when we close our end,
// Tor shuts down in its own thread, as if it had caught SIGTERM.
static boost::mutex mutexTor;
static boost::condition_variable condTor;
static tor_control_socket_t sockTorOwner = INVALID_TOR_CONTROL_SOCKET;
static bool fTorRunning = false;
static bool fTorStopRequested = false;

static void close_tor_owner_socket()
{
    if (sockTorOwner != INVALID_TOR_CONTROL_SOCKET)
    {
#ifdef WIN32
        closesocket(sockTorOwner);
#else
        close(sockTorOwner);
#endif
        sockTorOwner = INVALID_TOR_CONTROL_SOCKET;
    }
}

char const* coin_tor_data_directory()
{
    static std::string const retrieved = (GetDataDir() / "tor").string();
    return retrieved.c_str();
}

char const* coin_service_directory()
{
    static std::string const retrieved = (GetDataDir() / "onion").string();
    return retrieved.c_str();
}

int check_interrupted()
{
    return boost::this_thread::interruption_requested() ? 1 : 0;
}

class InitializationManager {
public:
    static InitializationManager& getInstance() {
        static InitializationManager instance;
        return instance;
    }

    void setInitialized() {
        boost::lock_guard<boost::mutex> lock(mutex_);
        isInitialized_ = true;
        cv_.notify_all();
    }

    void waitInitialized() {
        boost::unique_lock<boost::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return isInitialized_; });
    }

private:
    InitializationManager() : isInitialized_(false) {}

    boost::mutex mutex_;
    boost::condition_variable cv_;
    bool isInitialized_;

    InitializationManager(const InitializationManager&) = delete;
    InitializationManager& operator=(const InitializationManager&) = delete;
};

void set_initialized() {
    InitializationManager::getInstance().setInitialized();
}

void wait_initialized() {
    InitializationManager::getInstance().waitInitialized();
}

int run_tor_main(int argc, char* argv[])
{
    tor_main_configuration_t* cfg = tor_main_configuration_new();
    if (!cfg)
    {
        printf("run_tor_main(): can't allocate the Tor configuration\n");
        return 1;
    }
    if (tor_main_configuration_set_command_line(cfg, argc, argv) < 0)
    {
        printf("run_tor_main(): can't set the Tor command line\n");
        tor_main_configuration_free(cfg);
        return 1;
    }
    {
        boost::lock_guard<boost::mutex> lock(mutexTor);
        if (fTorStopRequested)
        {
            tor_main_configuration_free(cfg);
            return 0;
        }
        sockTorOwner = tor_main_configuration_setup_control_socket(cfg);
        if (sockTorOwner == INVALID_TOR_CONTROL_SOCKET)
        {
            printf("run_tor_main(): can't make the Tor control socket,\n"
                   "   Tor will not be stopped cleanly at shutdown\n");
        }
        fTorRunning = true;
    }

    int nResult = tor_run_main(cfg);

    {
        boost::lock_guard<boost::mutex> lock(mutexTor);
        close_tor_owner_socket();
        fTorRunning = false;
    }
    condTor.notify_all();
    tor_main_configuration_free(cfg);
    return nResult;
}

void shutdown_tor()
{
    boost::unique_lock<boost::mutex> lock(mutexTor);
    fTorStopRequested = true;
    if (!fTorRunning)
    {
        return;
    }
    printf("Stopping Tor...\n");
    close_tor_owner_socket();
    // Tor gives itself 10 seconds to stop before it asserts.
    boost::system_time const timeout = boost::get_system_time() +
                                       boost::posix_time::seconds(15);
    while (fTorRunning)
    {
        if (!condTor.timed_wait(lock, timeout))
        {
            break;
        }
    }
    if (fTorRunning)
    {
        printf("Tor did not stop within 15 seconds\n");
    }
    else
    {
        printf("Tor stopped\n");
    }
}

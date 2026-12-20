/* Copyright (c) 2014, Razor Developers */
/* See LICENSE for licensing information */

/**
 * \file toradapter.h
 * \brief Headers for toradapter.cpp
 **/

#ifndef TOR_RAZOR_H
#define TOR_RAZOR_H

// from netbase.h
extern unsigned short onion_port;
extern unsigned short p2p_port;

#ifdef __cplusplus
extern "C"
{
#endif

    char const* coin_tor_data_directory();
    char const* coin_service_directory();
    int check_interrupted();
    void set_initialized();
    void wait_initialized();
    // Runs Tor in the calling thread until shutdown_tor() is called
    // (replaces tor_main(), which can't be stopped from another thread).
    int run_tor_main(int argc, char* argv[]);
    // Asks Tor to exit and waits (up to 15 s) for run_tor_main() to return.
    void shutdown_tor();

#ifdef __cplusplus
}
#endif

#endif


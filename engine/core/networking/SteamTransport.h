// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef STEAMTRANSPORT_H
#define STEAMTRANSPORT_H

#include "NetworkTransport.h"
#include <memory>

namespace doriax {

    // Steam networking sockets: peers are reached by SteamID through the Steam relays,
    // no ports to open. The port is a virtual port, the address a SteamID64.
    // Needs DORIAX_STEAM and the Steam client running.
    class DORIAX_API SteamTransport : public NetworkTransport {
    private:
        struct Impl;
        std::unique_ptr<Impl> impl;

    public:
        SteamTransport();
        virtual ~SteamTransport();

        // starts the Steam API once, false without Steam
        static bool initSteam();
        static void shutdownSteam();
        // SteamID64 of who is logged in, 0 without Steam
        static uint64_t getLocalSteamId();

        virtual bool listen(uint16_t port, int maxConnections) override;
        virtual bool connect(const std::string& address, uint16_t port) override;
        virtual void close() override;

        virtual void poll(std::vector<NetworkEvent>& events) override;
        virtual bool send(uint32_t connection, const uint8_t* data, size_t size, NetworkDelivery delivery) override;
        virtual void flush() override;
        virtual void disconnect(uint32_t connection) override;
    };

}

#endif //STEAMTRANSPORT_H

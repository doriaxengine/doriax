// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef NETWORKDISCOVERY_H
#define NETWORKDISCOVERY_H

#include "Export.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace doriax {

    // A server found on the local network
    struct DORIAX_API NetworkHost {
        std::string address;
        uint16_t port = 0;
        std::string info;
    };

    // Servers announced and searched on the local network, over UDP and IPv4
    class DORIAX_API NetworkDiscovery {
    private:
        struct Found {
            uint32_t id;
            double time;
            NetworkHost host;
            // the same server by another address, for when this one is silent
            NetworkHost other;
            double otherTime;
        };

        intptr_t announceSocket = -1;
        uint16_t announcePort = 0;
        uint16_t hostPort = 0;
        std::string info;
        // a server may answer from several addresses
        uint32_t id = 0;

        intptr_t searchSocket = -1;
        uint16_t searchPort = 0;
        std::vector<Found> found;
        // who is called in a round, in order
        std::vector<uint32_t> targets;
        size_t called = 0;
        double roundStart = 0;
        // changes when a search stops, which a callback may do
        unsigned int generation = 0;

        std::string version;

        void answerCalls();
        void sendCalls(double time);
        void readAnswers(double time, std::vector<NetworkHost>& appeared);

    public:
        // also when its text changes
        std::function<void(const NetworkHost&)> onHostFound;
        std::function<void(const NetworkHost&)> onHostLost;

        NetworkDiscovery() = default;
        ~NetworkDiscovery();

        NetworkDiscovery(const NetworkDiscovery&) = delete;
        NetworkDiscovery& operator=(const NetworkDiscovery&) = delete;

        static std::string getLocalAddress();

        // servers of another version are not found
        void setVersion(const std::string& version);

        // port 0 is the default one
        bool announce(uint16_t port, uint16_t hostPort, const std::string& info);
        void stopAnnounce();

        bool startSearch(uint16_t port);
        void stopSearch();
        std::vector<NetworkHost> getFoundHosts() const;

        void update();
    };

}

#endif //NETWORKDISCOVERY_H

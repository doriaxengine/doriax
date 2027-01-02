// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "NetworkDiscovery.h"

#include "Log.h"
#include "NetworkSession.h"
#include "NetworkSocket.h"

#include <algorithm>
#include <random>

#ifdef _WIN32
    typedef int SocketSize;
#else
    #include <net/if.h>
    #include <sys/ioctl.h>
    typedef socklen_t SocketSize;
#endif

using namespace doriax;

namespace {
    // "DRXL"
    const uint32_t magic = 0x4C585244;
    const uint16_t defaultPort = 29560;
    const uint8_t callMessage = 1;
    const uint8_t answerMessage = 2;
    const size_t maxInfoSize = 256;
    // of a call, no answer is longer or it could flood others
    const size_t callSize = 300;
    const size_t maxFoundHosts = 256;
    // packets read in one update
    const int maxReads = 256;

    // seconds to call the whole network
    const double roundTime = 3.0;
    const int broadcastsPerRound = 3;
    const double lostTimeout = 5.0;

    struct LocalNetwork {
        uint32_t address;
        uint32_t mask;
    };

    sockaddr_in getSocketAddress(uint32_t address, uint16_t port){
        sockaddr_in result = {};
        result.sin_family = AF_INET;
        result.sin_addr.s_addr = htonl(address);
        result.sin_port = htons(port);

        return result;
    }

    uint32_t getAddress(const void* socketAddress){
        return ntohl(((const sockaddr_in*)socketAddress)->sin_addr.s_addr);
    }

    std::string addressToString(uint32_t address){
        return std::to_string(address >> 24) + "." + std::to_string((address >> 16) & 255) + "." +
            std::to_string((address >> 8) & 255) + "." + std::to_string(address & 255);
    }

    SocketHandle openSocket(uint16_t port){
        SocketHandle socket = startSockets() ? ::socket(AF_INET, SOCK_DGRAM, 0) : invalidSocket;
        if (socket == invalidSocket){
            return invalidSocket;
        }
        setNonBlocking(socket);
        int on = 1;
        setsockopt(socket, SOL_SOCKET, SO_BROADCAST, (const char*)&on, sizeof(on));

        sockaddr_in address = getSocketAddress(INADDR_ANY, port);
        if (bind(socket, (sockaddr*)&address, sizeof(address)) != 0){
            closeSocket(socket);
            return invalidSocket;
        }

        return socket;
    }

    void sendPacket(SocketHandle socket, const Packet& packet, uint32_t address, uint16_t port){
        sockaddr_in to = getSocketAddress(address, port);
        sendto(socket, (const char*)packet.getData(), (SocketSize)packet.getSize(), 0, (sockaddr*)&to, sizeof(to));
    }

    // false with nothing left to read
    bool receivePacket(SocketHandle socket, Packet& packet, uint32_t& address, uint16_t& port){
        uint8_t data[callSize];
        sockaddr_in from = {};
        SocketSize size = sizeof(from);
        int received = (int)recvfrom(socket, (char*)data, sizeof(data), 0, (sockaddr*)&from, &size);
#ifdef _WIN32
        // too long, or a device that refused a call
        if (received < 0 && WSAGetLastError() != WSAEWOULDBLOCK){
            received = 0;
        }
#endif
        if (received < 0){
            return false;
        }

        packet = Packet(data, (size_t)received);
        address = getAddress(&from);
        port = ntohs(from.sin_port);

        return true;
    }

    // the address packets leave by, nothing is sent
    uint32_t getRoutedAddress(){
        SocketHandle socket = ::socket(AF_INET, SOCK_DGRAM, 0);
        // 192.0.2.1, an address of no device
        sockaddr_in to = getSocketAddress(0xC0000201, 9);
        sockaddr_in from = {};
        SocketSize size = sizeof(from);
        bool routed = socket != invalidSocket && ::connect(socket, (sockaddr*)&to, sizeof(to)) == 0 &&
            getsockname(socket, (sockaddr*)&from, &size) == 0;
        closeSocket(socket);

        return routed ? getAddress(&from) : 0;
    }

    // the one packets leave by goes first
    std::vector<LocalNetwork> getLocalNetworks(){
        std::vector<LocalNetwork> networks;
        if (!startSockets()){
            return networks;
        }

        SocketHandle socket = ::socket(AF_INET, SOCK_DGRAM, 0);
#ifdef _WIN32
        INTERFACE_INFO interfaces[64];
        DWORD size = 0;
        if (WSAIoctl(socket, SIO_GET_INTERFACE_LIST, NULL, 0, interfaces, sizeof(interfaces), &size, NULL, NULL) == 0){
            const u_long flags = IFF_UP | IFF_BROADCAST;
            for (size_t i = 0; i < size / sizeof(INTERFACE_INFO); i++){
                if ((interfaces[i].iiFlags & flags) == flags){
                    networks.push_back({getAddress(&interfaces[i].iiAddress), getAddress(&interfaces[i].iiNetmask)});
                }
            }
        }
#else
        // getifaddrs is missing before Android 24
        alignas(ifreq) char buffer[8192];
        ifconf list = {};
        list.ifc_len = sizeof(buffer);
        list.ifc_buf = buffer;
        if (ioctl(socket, SIOCGIFCONF, &list) == 0){
            const int flags = IFF_UP | IFF_RUNNING | IFF_BROADCAST;
            for (int position = 0; position < list.ifc_len;){
                ifreq item = *(ifreq*)(buffer + position);
#ifdef __APPLE__
                position += (int)_SIZEOF_ADDR_IFREQ(item);
#else
                position += (int)sizeof(ifreq);
#endif
                bool ipv4 = item.ifr_addr.sa_family == AF_INET;
                uint32_t address = getAddress(&item.ifr_addr);
                if (ipv4 && ioctl(socket, SIOCGIFFLAGS, &item) == 0 && (item.ifr_flags & flags) == flags && ioctl(socket, SIOCGIFNETMASK, &item) == 0){
                    networks.push_back({address, getAddress(&item.ifr_addr)});
                }
            }
        }
#endif
        closeSocket(socket);

        uint32_t routed = getRoutedAddress();
        std::stable_partition(networks.begin(), networks.end(), [routed](const LocalNetwork& network){ return network.address == routed; });

        return networks;
    }

    // broadcasts get lost on a Wi-Fi, so the devices are also called one by one
    std::vector<uint32_t> getTargets(){
        std::vector<LocalNetwork> networks = getLocalNetworks();
        if (networks.empty()){
            return {INADDR_LOOPBACK};
        }

        // at most the 254 addresses beside its own
        uint32_t mask = networks[0].mask | 0xFFFFFF00;
        uint32_t first = networks[0].address & mask;
        uint32_t count = ~mask;

        std::vector<uint32_t> targets;
        for (int i = 0; i < broadcastsPerRound; i++){
            for (const LocalNetwork& network : networks){
                targets.push_back(network.address | ~network.mask);
            }
            for (uint32_t host = count * i / broadcastsPerRound; host < count * (i + 1) / broadcastsPerRound; host++){
                targets.push_back(first + host);
            }
        }

        return targets;
    }

}

NetworkDiscovery::~NetworkDiscovery(){
    stopAnnounce();
    stopSearch();
}

std::string NetworkDiscovery::getLocalAddress(){
    std::vector<LocalNetwork> networks = getLocalNetworks();

    return networks.empty() ? "" : addressToString(networks[0].address);
}

void NetworkDiscovery::setVersion(const std::string& version){
    bool changed = this->version != version;
    this->version = version;
    if (changed && searchSocket != -1){
        startSearch(searchPort);
    }
}

bool NetworkDiscovery::announce(uint16_t port, uint16_t hostPort, const std::string& info){
    if (info.size() > maxInfoSize){
        Log::error("Network: the text of an announce has at most %u bytes", (unsigned int)maxInfoSize);
        return false;
    }

    port = port ? port : defaultPort;
    if (announceSocket == -1 || announcePort != port || this->hostPort != hostPort){
        stopAnnounce();

        SocketHandle socket = openSocket(port);
        if (socket == invalidSocket){
            Log::error("Network: can't open UDP port %u to announce", (unsigned int)port);
            return false;
        }
        announceSocket = (intptr_t)socket;
        announcePort = port;
        this->hostPort = hostPort;
        id = std::random_device{}();
    }
    this->info = info;

    return true;
}

void NetworkDiscovery::stopAnnounce(){
    closeSocket((SocketHandle)announceSocket);
    announceSocket = -1;
}

bool NetworkDiscovery::startSearch(uint16_t port){
    stopSearch();

    SocketHandle socket = openSocket(0);
    if (socket == invalidSocket){
        Log::error("Network: can't open a UDP socket to search");
        return false;
    }
    searchSocket = (intptr_t)socket;
    searchPort = port ? port : defaultPort;

    return true;
}

void NetworkDiscovery::stopSearch(){
    closeSocket((SocketHandle)searchSocket);
    searchSocket = -1;
    generation++;
    found.clear();
    targets.clear();
}

std::vector<NetworkHost> NetworkDiscovery::getFoundHosts() const{
    std::vector<NetworkHost> hosts;
    for (const Found& item : found){
        hosts.push_back(item.host);
    }

    return hosts;
}

void NetworkDiscovery::answerCalls(){
    Packet answer;
    answer.writeUInt32(magic);
    answer.writeUInt8(answerMessage);
    answer.writeUInt32(id);
    answer.writeUInt16(hostPort);
    answer.writeString(info);

    const uint32_t versionHash = NetworkSession::hashName(version);
    Packet packet;
    uint32_t address;
    uint16_t port;
    for (int i = 0; i < maxReads && receivePacket((SocketHandle)announceSocket, packet, address, port); i++){
        bool call = packet.readUInt32() == magic && packet.readUInt8() == callMessage && packet.readUInt32() == versionHash;
        if (call && packet.isValid() && packet.getSize() == callSize){
            sendPacket((SocketHandle)announceSocket, answer, address, port);
        }
    }
}

void NetworkDiscovery::sendCalls(double time){
    if (targets.empty() || (called == targets.size() && time - roundStart >= roundTime)){
        targets = getTargets();
        called = 0;
        roundStart = time;
    }

    Packet call;
    call.writeUInt32(magic);
    call.writeUInt8(callMessage);
    call.writeUInt32(NetworkSession::hashName(version));
    const std::vector<uint8_t> padding(callSize - call.getSize());
    call.writeBytes(padding.data(), padding.size());

    size_t due = std::min(targets.size(), (size_t)(targets.size() * (time - roundStart) / roundTime) + 1);
    for (; called < due; called++){
        sendPacket((SocketHandle)searchSocket, call, targets[called], searchPort);
    }
}

void NetworkDiscovery::readAnswers(double time, std::vector<NetworkHost>& appeared){
    Packet packet;
    uint32_t address;
    uint16_t port;
    for (int i = 0; i < maxReads && receivePacket((SocketHandle)searchSocket, packet, address, port); i++){
        bool answer = packet.readUInt32() == magic && packet.readUInt8() == answerMessage;
        uint32_t hostId = packet.readUInt32();
        NetworkHost host;
        host.address = addressToString(address);
        host.port = packet.readUInt16();
        host.info = packet.readString();
        if (!answer || !packet.isValid()){
            continue;
        }

        // one announced again has another id
        auto isHost = [&host](const NetworkHost& known){ return known.address == host.address && known.port == host.port; };
        auto it = std::find_if(found.begin(), found.end(), [&](const Found& item){
            return item.id == hostId || isHost(item.host) || isHost(item.other);
        });
        if (it == found.end()){
            if (found.size() < maxFoundHosts){
                found.push_back({hostId, time, host, {}, 0});
                appeared.push_back(host);
            }
        }else if (it->host.address == host.address){
            // the other address was of the one before
            if (it->id != hostId){
                it->id = hostId;
                it->other = {};
                it->otherTime = 0;
            }
            it->time = time;
            if (it->host.info != host.info){
                it->host.info = host.info;
                appeared.push_back(host);
            }
        }else{
            it->id = hostId;
            it->other = host;
            it->otherTime = time;
        }
    }
}

void NetworkDiscovery::update(){
    if (announceSocket != -1){
        answerCalls();
    }
    if (searchSocket == -1){
        return;
    }

    double time = NetworkSession::getTime();
    std::vector<NetworkHost> appeared;
    std::vector<NetworkHost> lost;
    sendCalls(time);
    readAnswers(time, appeared);
    for (size_t i = 0; i < found.size();){
        Found& item = found[i];
        if (time - item.time <= lostTimeout){
            i++;
            continue;
        }

        lost.push_back(item.host);
        if (time - item.otherTime <= lostTimeout){
            item.host = item.other;
            item.time = item.otherTime;
            appeared.push_back(item.host);
        }else{
            found.erase(found.begin() + i);
        }
    }

    const unsigned int current = generation;
    for (size_t i = 0; i < lost.size() && generation == current; i++){
        if (onHostLost){
            onHostLost(lost[i]);
        }
    }
    for (size_t i = 0; i < appeared.size() && generation == current; i++){
        if (onHostFound){
            onHostFound(appeared[i]);
        }
    }
}

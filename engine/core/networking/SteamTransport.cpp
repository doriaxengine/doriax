// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SteamTransport.h"

#include "Log.h"

#include <steam/steam_api.h>

#include <cstdlib>
#include <map>

using namespace doriax;

namespace {
    bool steamStarted = false;
}

struct SteamTransport::Impl {
    HSteamListenSocket listenSocket = k_HSteamListenSocket_Invalid;
    HSteamNetPollGroup pollGroup = k_HSteamNetPollGroup_Invalid;
    int maxConnections = 0;
    uint32_t lastConnection = 0;
    std::map<uint32_t, HSteamNetConnection> connections;
    std::map<HSteamNetConnection, uint32_t> ids;
    // what the status callback found, handed out by the next poll
    std::vector<NetworkEvent> events;

    Impl(){
        pollGroup = SteamNetworkingSockets()->CreatePollGroup();
    }

    ~Impl(){
        for (auto& connection : connections){
            SteamNetworkingSockets()->CloseConnection(connection.second, 0, nullptr, false);
        }
        if (listenSocket != k_HSteamListenSocket_Invalid){
            SteamNetworkingSockets()->CloseListenSocket(listenSocket);
        }
        SteamNetworkingSockets()->DestroyPollGroup(pollGroup);
    }

    uint32_t add(HSteamNetConnection handle){
        uint32_t connection = ++lastConnection;
        connections[connection] = handle;
        ids[handle] = connection;
        SteamNetworkingSockets()->SetConnectionUserData(handle, connection);
        SteamNetworkingSockets()->SetConnectionPollGroup(handle, pollGroup);
        return connection;
    }

    void remove(HSteamNetConnection handle){
        auto it = ids.find(handle);
        if (it != ids.end()){
            events.push_back({NetworkEventType::DISCONNECTED, it->second, {}});
            connections.erase(it->second);
            ids.erase(it);
        }
        SteamNetworkingSockets()->CloseConnection(handle, 0, nullptr, false);
    }

    // Called by SteamAPI_RunCallbacks for every connection of this process
    STEAM_CALLBACK(Impl, onStatusChanged, SteamNetConnectionStatusChangedCallback_t){
        HSteamNetConnection handle = pParam->m_hConn;
        const SteamNetConnectionInfo_t& info = pParam->m_info;
        bool known = ids.count(handle) > 0;
        bool incoming = listenSocket != k_HSteamListenSocket_Invalid && info.m_hListenSocket == listenSocket;
        if (!known && !incoming){
            return;
        }

        switch (info.m_eState){
            case k_ESteamNetworkingConnectionState_Connecting:
                if (incoming && !known){
                    if ((int)connections.size() >= maxConnections){
                        SteamNetworkingSockets()->CloseConnection(handle, 0, "server full", false);
                    }else if (SteamNetworkingSockets()->AcceptConnection(handle) != k_EResultOK){
                        SteamNetworkingSockets()->CloseConnection(handle, 0, nullptr, false);
                    }else{
                        add(handle);
                    }
                }
                break;
            case k_ESteamNetworkingConnectionState_Connected:
                if (known){
                    events.push_back({NetworkEventType::CONNECTED, ids[handle], {}});
                }
                break;
            case k_ESteamNetworkingConnectionState_ClosedByPeer:
            case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
                if (info.m_eState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally){
                    Log::warn("Network: Steam connection lost: %s", info.m_szEndDebug);
                }
                remove(handle);
                break;
            default:
                break;
        }
    }
};

SteamTransport::SteamTransport() = default;

SteamTransport::~SteamTransport(){
    close();
}

bool SteamTransport::initSteam(){
    if (steamStarted){
        return true;
    }
    if (!SteamAPI_Init()){
        Log::error("Network: Steam failed to start. Is Steam running? Outside of Steam, steam_appid.txt must be next to the executable");
        return false;
    }
    // the relays are needed to reach peers, warming them up saves time on the first connection
    SteamNetworkingUtils()->InitRelayNetworkAccess();
    steamStarted = true;
    // Steam stays on for every later connection, it ends with the program
    std::atexit(shutdownSteam);
    return true;
}

void SteamTransport::shutdownSteam(){
    if (steamStarted){
        SteamAPI_Shutdown();
        steamStarted = false;
    }
}

uint64_t SteamTransport::getLocalSteamId(){
    if (!steamStarted || !SteamUser()){
        return 0;
    }
    return SteamUser()->GetSteamID().ConvertToUint64();
}

bool SteamTransport::listen(uint16_t port, int maxConnections){
    close();
    if (!initSteam()){
        return false;
    }
    impl = std::make_unique<Impl>();
    impl->maxConnections = maxConnections;
    impl->listenSocket = SteamNetworkingSockets()->CreateListenSocketP2P(port, 0, nullptr);
    if (impl->listenSocket == k_HSteamListenSocket_Invalid){
        Log::error("Network: can't listen on Steam virtual port %u", (unsigned int)port);
        impl.reset();
        return false;
    }
    return true;
}

bool SteamTransport::connect(const std::string& address, uint16_t port){
    close();
    char* end = nullptr;
    uint64_t steamId = std::strtoull(address.c_str(), &end, 10);
    CSteamID id((uint64)steamId);
    if (address.empty() || *end != '\0' || !id.IsValid()){
        Log::error("Network: %s is not a SteamID64", address.c_str());
        return false;
    }
    if (!initSteam()){
        return false;
    }
    impl = std::make_unique<Impl>();
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    HSteamNetConnection handle = SteamNetworkingSockets()->ConnectP2P(identity, port, 0, nullptr);
    if (handle == k_HSteamNetConnection_Invalid){
        impl.reset();
        return false;
    }
    impl->add(handle);
    return true;
}

void SteamTransport::close(){
    impl.reset();
}

void SteamTransport::poll(std::vector<NetworkEvent>& events){
    if (!impl){
        return;
    }
    SteamAPI_RunCallbacks();
    for (NetworkEvent& event : impl->events){
        events.push_back(std::move(event));
    }
    impl->events.clear();

    ISteamNetworkingMessage* messages[64];
    int count;
    do {
        count = SteamNetworkingSockets()->ReceiveMessagesOnPollGroup(impl->pollGroup, messages, 64);
        for (int i = 0; i < count; i++){
            uint32_t connection = (uint32_t)messages[i]->m_nConnUserData;
            if (impl->connections.count(connection)){
                NetworkEvent received{NetworkEventType::RECEIVED, connection, {}};
                const uint8_t* data = (const uint8_t*)messages[i]->m_pData;
                received.data.assign(data, data + messages[i]->m_cbSize);
                events.push_back(std::move(received));
            }
            messages[i]->Release();
        }
    } while (count == 64);
}

bool SteamTransport::send(uint32_t connection, const uint8_t* data, size_t size, NetworkDelivery delivery){
    if (!impl){
        return false;
    }
    auto it = impl->connections.find(connection);
    if (it == impl->connections.end()){
        return false;
    }
    if (size > (size_t)k_cbMaxSteamNetworkingSocketsMessageSizeSend){
        Log::error("Network: a Steam message can't be over %i bytes", k_cbMaxSteamNetworkingSocketsMessageSizeSend);
        return false;
    }
    int flags = (delivery == NetworkDelivery::RELIABLE) ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_Unreliable;
    return SteamNetworkingSockets()->SendMessageToConnection(it->second, data, (uint32)size, flags, nullptr) == k_EResultOK;
}

void SteamTransport::flush(){
    if (!impl){
        return;
    }
    for (auto& connection : impl->connections){
        SteamNetworkingSockets()->FlushMessagesOnConnection(connection.second);
    }
}

void SteamTransport::disconnect(uint32_t connection){
    if (!impl){
        return;
    }
    auto it = impl->connections.find(connection);
    if (it != impl->connections.end()){
        // lingers to deliver the reliable messages already sent
        SteamNetworkingSockets()->CloseConnection(it->second, 0, nullptr, true);
        impl->ids.erase(it->second);
        impl->connections.erase(it);
    }
}

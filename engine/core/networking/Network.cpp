// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Network.h"

#include "Scene.h"
#include "subsystem/NetworkSystem.h"
#include "WebSocketTransport.h"
#ifndef __EMSCRIPTEN__
#include "ENetTransport.h"
#endif

using namespace doriax;

FunctionSubscribe<void(int)> Network::onPeerConnected;
FunctionSubscribe<void(int)> Network::onPeerDisconnected;
FunctionSubscribe<void()> Network::onConnected;
FunctionSubscribe<void(std::string)> Network::onConnectionFailed;
FunctionSubscribe<void()> Network::onDisconnected;
FunctionSubscribe<void(std::string, int, std::string)> Network::onHostFound;
FunctionSubscribe<void(std::string, int)> Network::onHostLost;

#ifndef __EMSCRIPTEN__
namespace {
    // of the session announced, one that closed is announced no more
    unsigned int announcedGeneration = 0;

    NetworkDiscovery& getDiscovery(){
        static NetworkDiscovery discovery;
        static bool started = false;

        if (!started){
            started = true;
            discovery.onHostFound = [](const NetworkHost& host){ Network::onHostFound.call(host.address, host.port, host.info); };
            discovery.onHostLost = [](const NetworkHost& host){ Network::onHostLost.call(host.address, host.port); };
        }

        return discovery;
    }
}
#endif

NetworkSession& Network::getSession(){
    static NetworkSession session;
    static bool started = false;

    if (!started){
        started = true;
        session.onPeerConnected = [](int peer){ onPeerConnected.call(peer); };
        session.onPeerDisconnected = [](int peer){ onPeerDisconnected.call(peer); };
        session.onConnected = [](){ onConnected.call(); };
        session.onConnectionFailed = [](const std::string& reason){ onConnectionFailed.call(reason); };
        session.onDisconnected = [](){ onDisconnected.call(); };
    }

    return session;
}

void Network::update(){
    if (!callGuarded("Network", [](){ getSession().update(); })){
        getSession().close();
    }

#ifndef __EMSCRIPTEN__
    if (getSession().getGeneration() != announcedGeneration){
        stopAnnounce();
    }
    callGuarded("Network", [](){ getDiscovery().update(); });
#endif
}

void Network::flush(){
    if (!callGuarded("Network", [](){ getSession().flush(); })){
        getSession().close();
    }
}

void Network::clearSubscriptions(){
    onPeerConnected.clear();
    onPeerDisconnected.clear();
    onConnected.clear();
    onConnectionFailed.clear();
    onDisconnected.clear();
    onHostFound.clear();
    onHostLost.clear();

    getSession().clearRpcs();
    NetworkSystem::removeSyncsByTag("");
}

void Network::removeSubscriptionsByTag(const std::string& substring){
    onPeerConnected.removeByTagSubstring(substring);
    onPeerDisconnected.removeByTagSubstring(substring);
    onConnected.removeByTagSubstring(substring);
    onConnectionFailed.removeByTagSubstring(substring);
    onDisconnected.removeByTagSubstring(substring);
    onHostFound.removeByTagSubstring(substring);
    onHostLost.removeByTagSubstring(substring);

    getSession().removeRpcsByTag(substring);
    NetworkSystem::removeSyncsByTag(substring);
}

void Network::reset(){
    getSession().close();
    stopAnnounce();
    stopSearch();
    setVersion("");
    getSession().setSimulation(0, 0, 0);
}

bool Network::host(uint16_t port, int maxPeers){
#ifdef __EMSCRIPTEN__
    Log::error("Network: a browser can't host, only hostOffline");
    return false;
#else
    std::vector<std::unique_ptr<NetworkTransport>> transports;
    transports.push_back(std::make_unique<ENetTransport>());
    transports.push_back(std::make_unique<WebSocketTransport>());

    return getSession().host(std::move(transports), port, maxPeers);
#endif
}

bool Network::host(std::unique_ptr<NetworkTransport> transport, uint16_t port, int maxPeers){
    if (!transport){
        Log::error("Network: no transport to host");
        return false;
    }

    std::vector<std::unique_ptr<NetworkTransport>> transports;
    transports.push_back(std::move(transport));

    return getSession().host(std::move(transports), port, maxPeers);
}

bool Network::hostOffline(){
    return getSession().host({}, 0, 0);
}

bool Network::connect(const std::string& address, uint16_t port){
    bool url = address.find("://") != std::string::npos;
    if (!url && port == 0){
        Log::error("Network: no port to connect to %s", address.c_str());
        return false;
    }

#ifndef __EMSCRIPTEN__
    if (!url){
        return getSession().connect(std::make_unique<ENetTransport>(), address, port);
    }
#endif

    return getSession().connect(std::make_unique<WebSocketTransport>(), address, port);
}

bool Network::connect(std::unique_ptr<NetworkTransport> transport, const std::string& address, uint16_t port){
    if (!transport){
        Log::error("Network: no transport to connect");
        return false;
    }

    return getSession().connect(std::move(transport), address, port);
}

void Network::close(){
    getSession().close();
}

void Network::disconnect(int peer){
    getSession().disconnect(peer);
}

bool Network::announce(const std::string& info, uint16_t port){
#ifndef __EMSCRIPTEN__
    if (getSession().getPort() != 0){
        if (getSession().getGeneration() != announcedGeneration){
            stopAnnounce();
            announcedGeneration = getSession().getGeneration();
        }

        return getDiscovery().announce(port, getSession().getPort(), info);
    }
#endif
    Log::error("Network: only a server with a port can be announced");
    return false;
}

void Network::stopAnnounce(){
#ifndef __EMSCRIPTEN__
    getDiscovery().stopAnnounce();
#endif
}

bool Network::startSearch(uint16_t port){
#ifdef __EMSCRIPTEN__
    Log::error("Network: a browser can't search the local network");
    return false;
#else
    return getDiscovery().startSearch(port);
#endif
}

void Network::stopSearch(){
#ifndef __EMSCRIPTEN__
    getDiscovery().stopSearch();
#endif
}

std::vector<NetworkHost> Network::getFoundHosts(){
#ifdef __EMSCRIPTEN__
    return {};
#else
    return getDiscovery().getFoundHosts();
#endif
}

std::string Network::getLocalAddress(){
#ifdef __EMSCRIPTEN__
    return "";
#else
    return NetworkDiscovery::getLocalAddress();
#endif
}

NetworkState Network::getState(){
    return getSession().getState();
}

bool Network::isServer(){
    return getSession().getState() == NetworkState::HOSTING;
}

bool Network::isConnected(){
    return getSession().getState() == NetworkState::CONNECTED;
}

int Network::getId(){
    return getSession().getId();
}

std::vector<int> Network::getPeers(){
    return getSession().getPeers();
}

float Network::getPing(int peer){
    return getSession().getPing(peer);
}

void Network::setVersion(const std::string& version){
    getSession().setVersion(version);
#ifndef __EMSCRIPTEN__
    getDiscovery().setVersion(version);
#endif
}

void Network::setSimulation(float latency, float jitter, float loss){
    getSession().setSimulation(latency, jitter, loss);
}

void Network::registerRawRpc(const std::string& name, NetworkSession::RpcHandler handler, const std::string& tag){
    getSession().registerRpc(name, std::move(handler), tag);
}

void Network::unregisterRpc(const std::string& name){
    getSession().unregisterRpc(name);
}

bool Network::sendRpc(int target, const std::string& name, const Packet& values, NetworkDelivery delivery){
    return getSession().rpc(target, name, values, delivery);
}

Entity Network::spawn(const std::string& bundle, Scene* scene, int owner){
    return scene ? scene->getSystem<NetworkSystem>()->spawn(bundle, owner) : NULL_ENTITY;
}

int Network::getOwner(Scene* scene, Entity entity){
    return scene ? scene->getSystem<NetworkSystem>()->getOwner(entity) : 0;
}

bool Network::isOwner(Scene* scene, Entity entity){
    int owner = getOwner(scene, entity);

    return owner != 0 && owner == getId();
}

void Network::syncRaw(Scene* scene, Entity entity, const std::string& name, std::function<void(Packet&)> read, std::function<void(Packet&)> write, const std::string& tag){
    if (scene){
        scene->getSystem<NetworkSystem>()->sync(entity, name, std::move(read), std::move(write), tag);
    }
}

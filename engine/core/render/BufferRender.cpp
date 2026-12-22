// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "BufferRender.h"
#include "Engine.h"

using namespace doriax;

BufferRender::BufferRender(){ }

BufferRender::BufferRender(const BufferRender& rhs) noexcept : backend(rhs.backend) { }

BufferRender& BufferRender::operator=(const BufferRender& rhs) noexcept { 
    backend = rhs.backend; 
    return *this; 
}

BufferRender::~BufferRender(){
    //Cannot destroy because its a handle
}

void BufferRender::setContentHash(uint64_t hash){
    backend.setContentHash(hash);
}

bool BufferRender::createBuffer(unsigned int size, void* data, BufferType type, BufferUsage usage){
    if (Engine::isViewLoaded() && !isCreated())
        return backend.createBuffer(size, data, type, usage);
    else
        return false;
}

void BufferRender::updateBuffer(unsigned int size, const void* data){
    backend.updateBuffer(size, data);
}

BufferRender BufferRender::transient(BufferType type, unsigned int size, const void* data){
    BufferRender result;
    result.backend = SokolBuffer::transient(type, size, data);
    return result;
}

void BufferRender::destroyBuffer(){
    backend.destroyBuffer();
}

bool BufferRender::isCreated(){
    return backend.isCreated();
}

BufferUsage BufferRender::getCreatedUsage() const{
    return backend.getCreatedUsage();
}

size_t BufferRender::getCreatedSize() const{
    return backend.getCreatedSize();
}
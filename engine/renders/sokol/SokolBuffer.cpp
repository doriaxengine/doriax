// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SokolBuffer.h"
#include "Log.h"
#include "SokolCmdQueue.h"
#include "SokolObject.h"
#include "Engine.h"
#include "SokolResourceCache.h"
#include "pool/MeshLodPool.h"
#include <algorithm>
#include <tuple>
#include <map>
#include <vector>

using namespace doriax;

namespace {
    // type, size and a hash of the bytes, the way the LOD cache identifies geometry
    using BufferKey = std::tuple<int, size_t, uint64_t>;

    SokolResourceCache<BufferKey, sg_buffer>& getSharedBuffers(){
        // never destroyed: buffers can be released at exit
        static auto* shared = new SokolResourceCache<BufferKey, sg_buffer>();
        return *shared;
    }

    sg_buffer makeImmutable(sg_buffer_desc desc);
}

SokolBuffer::SokolBuffer(){
    buffer.id = SG_INVALID_ID;
    view.id = SG_INVALID_ID;
}

SokolBuffer::SokolBuffer(const SokolBuffer& rhs) noexcept: buffer(rhs.buffer), view(rhs.view), createdUsage(rhs.createdUsage), contentHash(rhs.contentHash) {}

SokolBuffer& SokolBuffer::operator=(const SokolBuffer& rhs) noexcept{
    buffer = rhs.buffer;
    view = rhs.view;
    createdUsage = rhs.createdUsage;
    contentHash = rhs.contentHash;
    return *this;
}

void SokolBuffer::setContentHash(uint64_t hash){
    contentHash = hash;
}

bool SokolBuffer::createBuffer(unsigned int size, void* data, BufferType type, BufferUsage usage){
    sg_buffer_desc vbuf_desc = {0};

    createdUsage = usage;

    if (usage == BufferUsage::IMMUTABLE){
        vbuf_desc.size = (size_t)size;
        if (data) vbuf_desc.data = {data, (size_t)size};
    }else{
        vbuf_desc.size = (size_t)size;
    }

    if (type == BufferType::INDIRECT_STORAGE_BUFFER){
        if (!sg_query_features().compute || usage != BufferUsage::IMMUTABLE || size % 4) return false;
        vbuf_desc.usage.indirect_buffer = true;
        vbuf_desc.usage.storage_buffer = true;
    } else if (type == BufferType::VERTEX_STORAGE_BUFFER){
        const auto features = sg_query_features();
        if (!features.compute || features.separate_buffer_types) return false;
        vbuf_desc.usage.vertex_buffer = true;
        vbuf_desc.usage.storage_buffer = true;
    } else if (type == BufferType::VERTEX_BUFFER){
        vbuf_desc.usage.vertex_buffer = true;
    } else if (type == BufferType::INDEX_BUFFER){
        vbuf_desc.usage.index_buffer = true;
    } else if (type == BufferType::STORAGE_BUFFER){
        vbuf_desc.usage.storage_buffer = true;
    }

    // Reset the draw arguments by copy before compute writes the instance counts.
    vbuf_desc.usage.copy_dst = usage != BufferUsage::IMMUTABLE || type == BufferType::INDIRECT_STORAGE_BUFFER;

    if (Engine::isAsyncThread()){
        buffer = SokolCmdQueue::add_command_make_buffer(vbuf_desc);
    }else if (usage == BufferUsage::IMMUTABLE && data && size > 0 &&
            (type == BufferType::VERTEX_BUFFER || type == BufferType::INDEX_BUFFER)){
        // the layout belongs to each pipeline, so equal bytes can share one buffer
        BufferKey key((int)type, size, contentHash ? contentHash : MeshLodPool::hash(0, data, size));
        buffer = getSharedBuffers().get(key, [&](){ return makeImmutable(vbuf_desc); },
            [](sg_buffer created){ return sg_query_buffer_state(created) == SG_RESOURCESTATE_VALID; });
    }else{
        buffer = sg_make_buffer(vbuf_desc);
    }

    if (vbuf_desc.usage.storage_buffer && buffer.id != SG_INVALID_ID){
        sg_view_desc view_desc = {0};
        view_desc.storage_buffer.buffer = buffer;

        if (Engine::isAsyncThread()){
            view = SokolCmdQueue::add_command_make_view(view_desc);
        }else{
            view = sg_make_view(view_desc);
        }
    }

    if (buffer.id != SG_INVALID_ID)
        return true;

    return false;
}

// called by draw
void SokolBuffer::updateBuffer(unsigned int size, const void* data){
    if (buffer.id != SG_INVALID_ID && data && size > 0){
        if (Engine::isAsyncThread()){
            SokolCmdQueue::add_command_update_buffer(buffer, {data, (size_t)size});
        }else{
            upload(buffer, {data, (size_t)size});
            SokolObject::resetAppliedState();
        }
    }
}

namespace {
    // A commit allows reuse, but several scene and swapchain commits can
    // belong to one editor frame. Age each page independently of its siblings.
    constexpr uint64_t idleCommits = 60;
    uint64_t uploadCommit = 0;
    struct UploadPage {
        sg_buffer buffer;
        uint64_t lastUse;
    };
    struct UploadPool {
        std::vector<UploadPage> pages;
        size_t used = 0;
    };
    std::map<std::tuple<size_t, bool, bool>, UploadPool> uploads;

#if defined(SOKOL_VULKAN)
    size_t transientBytes = 0;
    bool overflowReported = false;
    std::vector<sg_buffer> overflowPages;

    // Vulkan drops writes beyond the per-frame transient staging limit.
    // Initial data uses Sokol's chunked copy path, which handles large batches.
    sg_buffer makeOverflowPage(sg_range data, bool staging, bool index){
        sg_buffer_desc desc = {};
        desc.usage.vertex_buffer = !index;
        desc.usage.index_buffer = index;
        desc.usage.copy_src = staging;
        desc.data = data;
        auto page = sg_make_buffer(desc);
        if (sg_query_buffer_state(page) != SG_RESOURCESTATE_VALID){
            sg_destroy_buffer(page);
            return {};
        }
        overflowPages.push_back(page);
        SokolObject::resetAppliedState();
        return page;
    }
#endif

    sg_buffer takePage(size_t capacity, bool staging, bool index){
        auto& pool = uploads[{capacity, staging, index}];
        if (pool.used == pool.pages.size()){
            sg_buffer_desc desc = {};
            desc.size = capacity;
            desc.usage.write_transient = true;
            if (staging){
                desc.usage.copy_src = true;
                desc.usage.staging_buffer = !index;
                desc.usage.staging_index_buffer = index;
            }else{
                desc.usage.vertex_buffer = !index;
                desc.usage.index_buffer = index;
            }
            auto page = sg_make_buffer(desc);
            if (sg_query_buffer_state(page) != SG_RESOURCESTATE_VALID){
                sg_destroy_buffer(page);
                return {};
            }
            pool.pages.push_back({page, uploadCommit});
        }
        auto& page = pool.pages[pool.used++];
        page.lastUse = uploadCommit;
        return page.buffer;
    }

    void writeTo(sg_buffer page, size_t offset, sg_range data){
        sg_write_buffer_desc write = {};
        write.src.data = data;
        write.dst.buffer = page;
        write.dst.offset = offset;
        sg_write_buffer_transient(write);
        SokolObject::resetAppliedState();
    }

    sg_buffer writePage(sg_range data, bool staging, bool index){
#if defined(SOKOL_VULKAN)
        // Sokol aligns each transient buffer write to 16 bytes.
        const size_t aligned = (data.size + 15) & ~size_t(15);
        if (transientBytes + aligned > size_t(sg_query_desc().vulkan.transient_staging_buffer_size)){
            if (!overflowReported){
                Log::warn("Vulkan uploads exceeded %d MiB. Extra uploads may stall the graphics queue. "
                          "Increase Vulkan Upload Budget in Project Settings if this happens regularly.",
                          Engine::getVulkanUploadBudgetMiB());
                overflowReported = true;
            }
            return makeOverflowPage(data, staging, index);
        }
        transientBytes += aligned;
#endif
        size_t capacity = 256;
        while (capacity < data.size) capacity *= 2;
        sg_buffer page = takePage(capacity, staging, index);
        if (page.id) writeTo(page, 0, data);
        return page;
    }

#if defined(SOKOL_VULKAN)
    // Sokol waits for the graphics queue after copying the initial data of a buffer or image.
    // New ones share a page instead, copied ahead of the next pass.
    std::vector<sg_copy_buffer_to_buffer_desc> stagedBuffers;
    std::vector<sg_copy_buffer_to_image_desc> stagedImages;
    sg_buffer stagePage = {};
    size_t stageCapacity = 0;
    size_t stageUsed = 0;
    // what the frame has no room for, one more page that waits for the queue once
    constexpr size_t maxOverflow = 64 * 1024 * 1024;
    std::vector<unsigned char> overflow;
    bool insidePass = false;

    bool hasStageRoom(size_t size){
        // the last quarter stays for the updates of the frame
        return transientBytes + size <= size_t(sg_query_desc().vulkan.transient_staging_buffer_size) / 4 * 3;
    }

    // The overflow has no page until the copy. Returns false when it is full too.
    bool stageData(sg_range data, sg_buffer& page, size_t& offset){
        const size_t aligned = (data.size + 15) & ~size_t(15);
        if (!hasStageRoom(aligned)){
            if (overflow.size() + aligned > maxOverflow) return false;
            const auto* bytes = static_cast<const unsigned char*>(data.ptr);
            offset = overflow.size();
            overflow.insert(overflow.end(), bytes, bytes + data.size);
            overflow.resize(offset + aligned);
            return true;
        }
        if (!stagePage.id || stageUsed + aligned > stageCapacity){
            stageCapacity = 1024 * 1024;
            while (stageCapacity < aligned) stageCapacity *= 2;
            stagePage = takePage(stageCapacity, true, false);
            stageUsed = 0;
        }
        if (!stagePage.id) return false;
        writeTo(stagePage, stageUsed, data);
        page = stagePage;
        offset = stageUsed;
        stageUsed += aligned;
        transientBytes += aligned;
        return true;
    }
#endif

    sg_buffer makeImmutable(sg_buffer_desc desc){
#if defined(SOKOL_VULKAN)
        sg_copy_buffer_to_buffer_desc copy = {};
        if (!insidePass && stageData(desc.data, copy.src.buffer, copy.src.offset)){
            copy.size = desc.data.size;
            desc.data = {};
            desc.usage.copy_dst = true;
            copy.dst.buffer = sg_make_buffer(desc);
            stagedBuffers.push_back(copy);
            return copy.dst.buffer;
        }
#endif
        return sg_make_buffer(desc);
    }
}

void SokolBuffer::initImage(sg_image image, sg_image_desc desc){
#if defined(SOKOL_VULKAN)
    // a remade image drops the data it did not get yet
    stagedImages.erase(std::remove_if(stagedImages.begin(), stagedImages.end(),
        [&](const auto& copy){ return copy.dst.image.id == image.id; }), stagedImages.end());

    sg_copy_buffer_to_image_desc copy = {};
    if (desc.data.size > 0 && !insidePass && stageData(desc.data, copy.src.buffer, copy.src.offset)){
        copy.dst.image = image;
        for (int level = 0; level < std::max(desc.num_mipmaps, 1); level++){
            const int width = std::max(desc.width >> level, 1);
            const int height = std::max(desc.height >> level, 1);
            copy.dst.mip_level = level;
            stagedImages.push_back(copy);
            copy.src.offset += size_t(sg_query_surface_pitch(desc.pixel_format, width, height, 1)) * desc.num_slices;
        }
        desc.data = {};
        desc.usage.copy_dst = true;
    }
#endif
    sg_init_image(image, desc);
}

void SokolBuffer::initEmptyImage(sg_image image, sg_image_desc desc){
    desc.data = {};
#if defined(SOKOL_VULKAN)
    desc.usage.copy_dst = true;
#else
    desc.usage.write_unsealed = true;
#endif
    sg_init_image(image, desc);
}

bool SokolBuffer::writeRows(sg_image image, int level, int y, int width, int rows, sg_range data){
#if defined(SOKOL_VULKAN)
    sg_copy_buffer_to_image_desc write = {};
    if (!stageData(data, write.src.buffer, write.src.offset)) return false;
#else
    sg_write_image_desc write = {};
    write.src.data = data;
#endif
    write.src.bytes_per_row = int(data.size / rows);
    write.src.bytes_per_slice = int(data.size);
    write.dst.image = image;
    write.dst.mip_level = level;
    write.dst.y = y;
    write.size = {width, rows, 1};
#if defined(SOKOL_VULKAN)
    stagedImages.push_back(write);
#else
    sg_write_image_unsealed(write);
#endif
    return true;
}

bool SokolBuffer::finishImage(sg_image image){
#if defined(SOKOL_VULKAN)
    // the copies come before the next pass
    return !insidePass || std::none_of(stagedImages.begin(), stagedImages.end(),
        [&](const auto& copy){ return copy.dst.image.id == image.id; });
#else
    sg_seal_image(image);
    return true;
#endif
}

bool SokolBuffer::hasUploadRoom(size_t size){
#if defined(SOKOL_VULKAN)
    return hasStageRoom(size);
#else
    (void)size;
    return true;
#endif
}

void SokolBuffer::copyStaged(){
#if defined(SOKOL_VULKAN)
    sg_buffer overflowPage = {};
    if (!overflow.empty()) overflowPage = makeOverflowPage({overflow.data(), overflow.size()}, true, false);
    // leaves out the ones that failed or were destroyed already
    for (auto& copy : stagedBuffers){
        if (sg_query_buffer_state(copy.dst.buffer) != SG_RESOURCESTATE_VALID) continue;
        if (!copy.src.buffer.id) copy.src.buffer = overflowPage;
        sg_copy_buffer_to_buffer(copy);
    }
    for (auto& copy : stagedImages){
        if (sg_query_image_state(copy.dst.image) != SG_RESOURCESTATE_VALID) continue;
        if (!copy.src.buffer.id) copy.src.buffer = overflowPage;
        sg_copy_buffer_to_image(copy);
    }
    stagedBuffers.clear();
    stagedImages.clear();
    std::vector<unsigned char>().swap(overflow);
    stagePage = {}; // a page takes no more data once copied
#endif
}

void SokolBuffer::setInsidePass(bool inside){
#if defined(SOKOL_VULKAN)
    insidePass = inside;
#else
    (void)inside;
#endif
}

void SokolBuffer::finishUploads(){
#if defined(SOKOL_VULKAN)
    for (auto page : overflowPages) sg_destroy_buffer(page);
    overflowPages.clear();
    transientBytes = 0;
#endif
    for (auto& entry : uploads){
        auto& pool = entry.second;
        // Pages are always consumed from the front, so the oldest are last.
        while (!pool.pages.empty() && uploadCommit - pool.pages.back().lastUse >= idleCommits){
            sg_destroy_buffer(pool.pages.back().buffer);
            pool.pages.pop_back();
        }
        pool.used = 0;
    }
    ++uploadCommit;
}

SokolBuffer SokolBuffer::transient(BufferType type, unsigned int size, const void* data){
    SokolBuffer result;
    if (data && size && !Engine::isAsyncThread())
        result.buffer = writePage({data, size}, false, type == BufferType::INDEX_BUFFER);
    return result;
}

void SokolBuffer::upload(sg_buffer buffer, sg_range data){
    sg_copy_buffer_to_buffer_desc copy = {};
    copy.src.buffer = writePage(data, true, sg_query_features().separate_buffer_types && sg_query_buffer_usage(buffer).index_buffer);
    copy.dst.buffer = buffer;
    copy.size = data.size;
    if (copy.src.buffer.id) sg_copy_buffer_to_buffer(copy);
}

void SokolBuffer::upload(sg_image image, sg_range data){
    sg_copy_buffer_to_image_desc copy = {};
    copy.src.buffer = writePage(data, true, false);
    copy.dst.image = image;
    if (!copy.src.buffer.id) return;
    // level by level, all the slices of each
    const sg_pixel_format format = sg_query_image_pixelformat(image);
    int width = sg_query_image_width(image);
    int height = sg_query_image_height(image);
    for (int level = 0; level < sg_query_image_num_mipmaps(image); level++){
        copy.dst.mip_level = level;
        sg_copy_buffer_to_image(copy);
        copy.src.offset += (size_t)sg_query_surface_pitch(format, width, height, 1) * sg_query_image_num_slices(image);
        width = std::max(width / 2, 1);
        height = std::max(height / 2, 1);
    }
}

void SokolBuffer::destroyBuffer(){
    if (view.id != SG_INVALID_ID && sg_isvalid()){
        if (Engine::isAsyncThread()){
            SokolCmdQueue::add_command_destroy_view(view);
        }else{
            sg_destroy_view(view);
        }
    }
    if (buffer.id != SG_INVALID_ID && sg_isvalid() && getSharedBuffers().release(buffer)){
        if (Engine::isAsyncThread()){
            SokolCmdQueue::add_command_destroy_buffer(buffer);
        }else{
            sg_destroy_buffer(buffer);
        }
    }

    buffer.id = SG_INVALID_ID;
    view.id = SG_INVALID_ID;
}

bool SokolBuffer::isCreated(){
    if (buffer.id != SG_INVALID_ID && sg_isvalid()) {
        return sg_query_buffer_state(buffer) == SG_RESOURCESTATE_VALID;
    }

    return false;
}

BufferUsage SokolBuffer::getCreatedUsage() const{
    return createdUsage;
}

size_t SokolBuffer::getCreatedSize() const{
    return sg_query_buffer_size(buffer);
}

void SokolBuffer::clearSharedBuffers(){
#if defined(SOKOL_VULKAN)
    overflowPages.clear();
    stagedBuffers.clear();
    stagedImages.clear();
    overflow.clear();
    stagePage = {};
    transientBytes = 0;
    overflowReported = false;
#endif
    uploadCommit = 0;
    uploads.clear();
    getSharedBuffers().clear();
}

sg_buffer SokolBuffer::get(){
    return buffer;
}

sg_view SokolBuffer::getView(){
    return view;
}
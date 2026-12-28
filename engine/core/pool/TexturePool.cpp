// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "TexturePool.h"

#include "Engine.h"
#include "Log.h"
#include "thread/ResourceLoadingBudget.h"

#include <mutex>
#include <vector>

using namespace doriax;

namespace{
    // the editor's thumbnails load models on their own thread
    std::mutex& getCacheMutex(){
        static std::mutex* mutex = new std::mutex();
        return *mutex;
    }

    // false when a face has no pixels
    bool getFaces(std::array<TextureData,6>& data, int numFaces, void* faces[], size_t sizes[]){
        for (int f = 0; f < numFaces; f++){
            faces[f] = data.at(f).getData();
            sizes[f] = (size_t)data.at(f).getSize();
            if (!faces[f] || sizes[f] == 0){
                return false;
            }
        }

        return true;
    }
}

textures_t& TexturePool::getMap(){
    //To prevent similar problem of static init fiasco but on deinitialization
    //https://isocpp.org/wiki/faq/ctors#static-init-order-on-first-use
    static textures_t* map = new textures_t();
    return *map;
};

// Ids marked by invalidate() whose backend texture must be rebuilt. The stale texture is
// kept alive (holders may still bind it) until get() with fresh data swaps it in-place.
std::set<std::string>& TexturePool::getInvalidated(){
    static std::set<std::string>* invalidated = new std::set<std::string>();
    return *invalidated;
};

std::string TexturePool::getRenderId(const std::string& id, TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV){
	if (id.empty() || (minFilter == TextureFilter::LINEAR && magFilter == TextureFilter::LINEAR &&
	                   wrapU == TextureWrap::REPEAT && wrapV == TextureWrap::REPEAT)){
		return id;
	}
	return id + "|sampler=" + std::to_string((int)minFilter) + std::to_string((int)magFilter) +
	       std::to_string((int)wrapU) + std::to_string((int)wrapV);
}

std::shared_ptr<TextureRender> TexturePool::get(const std::string& id){
	std::lock_guard<std::mutex> lock(getCacheMutex());
	auto& map = getMap();
	auto it = map.find(id);

    if (it != map.end() && it->second && it->second->isCreated() && getInvalidated().count(id) == 0){
        return it->second;
    }

	return NULL;
}

std::shared_ptr<TextureRender> TexturePool::getUploading(const std::string& id){
	std::lock_guard<std::mutex> lock(getCacheMutex());
	auto it = getMap().find(id);

	return (it != getMap().end() && it->second && !it->second->isCreated()) ? it->second : nullptr;
}

std::shared_ptr<TextureRender> TexturePool::get(const std::string& id, TextureType type, const std::shared_ptr<std::array<TextureData,6>> &data, TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV, bool inParts){
	std::shared_ptr<TextureRender> shared;
	bool stale;
	{
		std::lock_guard<std::mutex> lock(getCacheMutex());
		auto& map = getMap();
		auto it = map.find(id);
		shared = (it != map.end()) ? it->second : nullptr;
		stale = getInvalidated().count(id) > 0;
	}

	if (shared && shared->isCreated() && !stale){
		return shared;
	}

	if (!data){
		return NULL;
	}

	int numFaces = (type == TextureType::TEXTURE_CUBE) ? 6 : 1;

	void* data_array[6];
	size_t size_array[6];

	if (!getFaces(*data, numFaces, data_array, size_array)){
		// Pixel data was released or never populated. Skip the upload so we
		// don't trigger Sokol's VALIDATE_IMAGEDATA_NODATA. The caller will
		// fall back and Texture::load() will refresh the data on a later try.
		Log::error("Texture data is empty: %s", id.c_str());
		return NULL;
	}

	if (!shared){
		shared = std::make_shared<TextureRender>();
	}

	TextureData& image = data->at(0);
	bool created = !stale && shared->isUploading(image);
	// only the main thread sends the parts
	if (created && Engine::isAsyncThread()){
		return shared;
	}
	if (!created){
		ResourceLoadingBudget::Scope budget;
		// Stale entry with fresh data: swap the backend texture now, inside a single call with
		// no draw in between and under the same handles, so holders never bind a destroyed texture.
		if (stale){
			created = shared->replaceTexture(id, image.getWidth(), image.getHeight(), image.getColorFormat(), type, numFaces, data_array, size_array, image.hasMipmaps());
			if (!created){
				shared->destroyTexture();
			}
		}
		// holders of a stale one take the new at once
		if (!created){
			created = shared->createTexture(id, image.getWidth(), image.getHeight(), image.getColorFormat(), type, numFaces, data_array, size_array, minFilter, magFilter, wrapU, wrapV, image.hasMipmaps(), inParts && !stale);
		}
	}
	if (!created){
		shared->destroyTexture();
		std::lock_guard<std::mutex> lock(getCacheMutex());
		getMap().erase(id);
		return NULL;
	}
	// one part at least, the others while the frame has time
	bool sent = true;
	while (shared->isUploading(image) && sent){
		{
			ResourceLoadingBudget::Scope budget;
			sent = shared->uploadPart(image);
		}
		sent = sent && ResourceLoadingBudget::canProcess(ResourceLoadingBudget::UPLOAD_PART);
	}
	//Log::debug("Create texture %s", id.c_str());
	shared->setTransparent(data->at(0).isTransparent());

	std::lock_guard<std::mutex> lock(getCacheMutex());
	getMap()[id] = shared;
	getInvalidated().erase(id);

	return shared;
}

void TexturePool::add(const std::string& id, std::shared_ptr<TextureRender> render){
	if (!id.empty() && render){
		std::lock_guard<std::mutex> lock(getCacheMutex());
		getMap()[id] = render;
		getInvalidated().erase(id);
	}
}

void TexturePool::remove(const std::string& id){
	std::lock_guard<std::mutex> lock(getCacheMutex());
	auto& map = getMap();
	auto it = map.find(id);
	if (it != map.end()){
		const int showing = it->second ? it->second->showing.load() : 0;
		if (it->second && it->second.use_count() - showing > 1){
			return;
		}
		// one still on screen is made again for whoever asks for it
		if (showing > 0){
			getInvalidated().insert(id);
			return;
		}
		if (it->second){
			it->second->destroyTexture();
		}
		//Log::debug("Remove texture %s", id.c_str());
		map.erase(it);
		getInvalidated().erase(id);
	}else{
		if (Engine::isViewLoaded()){
			Log::debug("Trying to destroy a non existent texture: %s", id.c_str());
		}
	}
}

// Unlike remove(), forces a rebuild even while other Texture instances still reference the
// pooled TextureRender. The backend texture is NOT destroyed here: reloading can take
// frames (async file load / SVG rasterization) and holders keep binding the old texture
// meanwhile, so it must stay alive. The id is only marked stale — get() then reports a miss
// so callers reload, and get() with data destroys and recreates the texture in-place inside
// the same shared object, letting every holder pick up the rebuilt texture. Unreferenced
// entries are destroyed and erased immediately, like remove().
void TexturePool::invalidate(const std::string& id){
	std::lock_guard<std::mutex> lock(getCacheMutex());
	auto& map = getMap();

	for (const std::string& key : getKeys(id, {"|sampler=", "|ibl|", "|probe|"})){
		auto it = map.find(key);

		if (!it->second || it->second.use_count() <= 1){
			if (it->second){
				it->second->destroyTexture();
			}
			map.erase(it);
		}else{
			getInvalidated().insert(key);
		}
	}
}

std::vector<std::string> TexturePool::getKeys(const std::string& id, const std::vector<std::string>& suffixes){
	auto& map = getMap();

	std::vector<std::string> keys;
	if (map.count(id)){
		keys.push_back(id);
	}
	for (const std::string& suffix : suffixes){
		const std::string prefix = id + suffix;
		for (auto it = map.lower_bound(prefix); it != map.end() && it->first.rfind(prefix, 0) == 0; ++it){
			keys.push_back(it->first);
		}
	}

	return keys;
}

bool TexturePool::contains(const std::string& id){
	std::lock_guard<std::mutex> lock(getCacheMutex());
	auto& map = getMap();
	// keys that start with the id sort right after it
	for (auto it = map.lower_bound(id); it != map.end() && it->first.compare(0, id.size(), id) == 0; ++it){
		if (it->first.size() == id.size() || it->first.compare(id.size(), 9, "|sampler=") == 0){
			return true;
		}
	}

	return false;
}

bool TexturePool::replace(const std::string& id, TextureType type, const std::shared_ptr<std::array<TextureData,6>>& data){
	int numFaces = (type == TextureType::TEXTURE_CUBE) ? 6 : 1;

	void* data_array[6];
	size_t size_array[6];

	if (!data || !getFaces(*data, numFaces, data_array, size_array)){
		return false;
	}

	std::lock_guard<std::mutex> lock(getCacheMutex());
	bool replaced = false;
	TextureData& face = data->at(0);
	for (const std::string& key : getKeys(id, {"|sampler="})){
		std::shared_ptr<TextureRender>& render = getMap()[key];
		if (render && render->replaceTexture(key, face.getWidth(), face.getHeight(), face.getColorFormat(), type, numFaces, data_array, size_array)){
			render->setTransparent(face.isTransparent());
			getInvalidated().erase(key);
			replaced = true;
		}
	}

	return replaced;
}

void TexturePool::clear(){
	std::lock_guard<std::mutex> lock(getCacheMutex());
	for (auto& it: getMap()) {
		if (it.second)
			it.second->destroyTexture();
	}
	//Log::debug("Remove all textures");
	getMap().clear();
	getInvalidated().clear();
}

void TexturePool::clearUnused(){
	std::vector<std::string> ids;
	{
		std::lock_guard<std::mutex> lock(getCacheMutex());
		ids.reserve(getMap().size());
		for (const auto& [id, _] : getMap()) {
			ids.push_back(id);
		}
	}
	for (const auto& id : ids) {
		remove(id);
	}
}

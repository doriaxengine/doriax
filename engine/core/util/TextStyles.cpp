// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "TextStyles.h"

using namespace doriax;

unsigned int TextStyles::version = 0;

std::map<std::string, std::string>& TextStyles::getMap(){
    //see FontPool::getMap
    static std::map<std::string, std::string>* map = new std::map<std::string, std::string>();
    return *map;
}

void TextStyles::set(const std::string& name, const std::string& tags){
    std::string& style = getMap()[name];
    if (style != tags){
        style = tags;
        version++;
    }
}

std::string TextStyles::get(const std::string& name){
    auto it = getMap().find(name);

    return it != getMap().end() ? it->second : "";
}

void TextStyles::remove(const std::string& name){
    if (getMap().erase(name) > 0)
        version++;
}

void TextStyles::clear(){
    if (!getMap().empty()){
        getMap().clear();
        version++;
    }
}

unsigned int TextStyles::getVersion(){
    return version;
}

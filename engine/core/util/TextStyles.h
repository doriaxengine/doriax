// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TextStyles_h
#define TextStyles_h

#include "Export.h"

#include <map>
#include <string>

namespace doriax {

    //[style=item] in a rich text stands for the tags of "item"
    class DORIAX_API TextStyles{

    private:
        static std::map<std::string, std::string>& getMap();

        static unsigned int version;

    public:
        static void set(const std::string& name, const std::string& tags);
        static std::string get(const std::string& name);
        static void remove(const std::string& name);
        static void clear();

        //changes with the styles, a text built with another is outdated
        static unsigned int getVersion();
    };

}

#endif /* TextStyles_h */

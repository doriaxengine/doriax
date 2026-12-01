// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SIGNATURE_H
#define SIGNATURE_H

#include <bitset>

namespace doriax {

    // a bit per registered component type, room for a project's own
    using Signature = std::bitset<128>;

}

#endif //SIGNATURE_H
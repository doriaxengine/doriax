// Standalone regression test for Ray::intersects(const OBB&).
// Build on Linux from the repository root:
// cxx_inputs=$(find engine/core engine/renders -type d -printf ' -I%p')
// g++ -std=c++17 -ffunction-sections -fdata-sections -Wl,--gc-sections \
//     $cxx_inputs -Iengine/libs/sokol engine/tests/ray_obb_test.cpp \
//     engine/core/math/{Ray,OBB,Vector3}.cpp -o /tmp/ray_obb_test
// /tmp/ray_obb_test

#include "Ray.h"
#include <cmath>
#include <iostream>

using namespace doriax;

struct TestCase {
    const char* name;
    Vector3 origin;
    Vector3 direction;
    Vector3 normal;
    float t;
    bool hit;
};

static bool check(const OBB& box, const TestCase& test) {
    const auto hit = Ray(test.origin, test.direction).intersects(box);
    const bool ok = hit.hit == test.hit && (!test.hit || (
        std::abs(hit.distance - test.t) < 1e-5f &&
        (hit.normal - test.normal).length() < 1e-5f &&
        (hit.point - (test.origin + test.direction * test.t)).length() < 1e-5f));
    std::cout << test.name << ": " << (ok ? "PASS" : "FAIL") << '\n';
    return ok;
}

int main() {
    const OBB box(Vector3(0, 0, 0), Vector3(1, 2, 3));
    const TestCase cases[] = {
        {"inside +X", {0, 0, 0}, {2, 0, 0}, {1, 0, 0}, .5f, true},
        {"inside -Y", {0, 0, 0}, {0, -4, 0}, {0, -1, 0}, .5f, true},
        {"inside differing exit axis", {.8f, -1.5f, 0}, {1, 3, 0}, {1, 0, 0}, .2f, true},
        {"outside entry", {-2, 0, 0}, {2, 0, 0}, {-1, 0, 0}, .5f, true},
        {"too short", {0, 0, 0}, {.5f, 0, 0}, {0, 0, 0}, 0, false},
        {"parallel miss", {2, 0, 0}, {0, 4, 0}, {0, 0, 0}, 0, false},
        {"surface outward", {1, 0, 0}, {2, 0, 0}, {1, 0, 0}, 0, true},
        {"surface inward", {1, 0, 0}, {-2, 0, 0}, {1, 0, 0}, 0, true},
        {"surface tangential", {1, 0, 0}, {0, 4, 0}, {0, 1, 0}, .5f, true},
        {"outside opposite side", {0, 3, 0}, {0, -2, 0}, {0, 1, 0}, .5f, true},
        {"box behind ray", {2, 0, 0}, {2, 0, 0}, {0, 0, 0}, 0, false},
    };
    int failures = 0;
    for (const auto& test : cases) {
        failures += !check(box, test);
    }

    const OBB rotated(Vector3(5, 2, 0), Vector3(1, 2, 3),
        Vector3(0, 1, 0), Vector3(-1, 0, 0), Vector3(0, 0, 1));
    failures += !check(rotated, {"rotated translated box exit", {5, 2, 0},
        {0, 2, 0}, {0, 1, 0}, .5f, true});
    return failures ? 1 : 0;
}

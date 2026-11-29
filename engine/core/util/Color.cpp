
// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Color.h"

#include <algorithm>
#include <math.h>

using namespace doriax;

float Color::GAMMA = 2.2;
float Color::INV_GAMMA = 1.0 / GAMMA;

// pow has no real result below zero, so a negative channel is black
static float powChannel(float channel, float exponent){
    return pow(std::max(0.0f, channel), exponent);
}

Vector3 Color::linearTosRGB(const float r, const float g, const float b){
    return linearTosRGB(Vector3(r, g, b));
}

Vector3 Color::linearTosRGB(Vector3 color){
    return Vector3(powChannel(color.x, INV_GAMMA), powChannel(color.y, INV_GAMMA), powChannel(color.z, INV_GAMMA));
}

Vector4 Color::linearTosRGB(const float r, const float g, const float b, const float a){
    return Vector4(linearTosRGB(Vector3(r, g, b)), a);
}

Vector4 Color::linearTosRGB(Vector4 color){
    return Vector4(linearTosRGB(Vector3(color.x, color.y, color.z)), color.w);
}

Vector3 Color::sRGBToLinear(const float r, const float g, const float b){
    return sRGBToLinear(Vector3(r, g, b));
}

Vector3 Color::sRGBToLinear(Vector3 srgbIn){
    return Vector3(powChannel(srgbIn.x, GAMMA), powChannel(srgbIn.y, GAMMA), powChannel(srgbIn.z, GAMMA));
}

Vector4 Color::sRGBToLinear(const float r, const float g, const float b, const float a){
    return Vector4(sRGBToLinear(Vector3(r, g, b)), a);
}

Vector4 Color::sRGBToLinear(Vector4 srgbIn){
    return Vector4(sRGBToLinear(Vector3(srgbIn.x, srgbIn.y, srgbIn.z)), srgbIn.w);
}
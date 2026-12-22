// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Fog.h"
#include "util/Color.h"

using namespace doriax;

Fog::Fog(Scene* scene): EntityHandle(scene){
    addComponent<FogComponent>();
}

Fog::Fog(Scene* scene, Entity entity): EntityHandle(scene, entity){
}

Fog::~Fog(){
}

FogType Fog::getType() const{
    FogComponent& fog = getComponent<FogComponent>();
    return fog.type;
}

Vector3 Fog::getColor() const{
    FogComponent& fog = getComponent<FogComponent>();
    return Color::linearTosRGB(fog.color);
}

float Fog::getDensity() const{
    FogComponent& fog = getComponent<FogComponent>();
    return fog.density;
}

float Fog::getLinearStart() const{
    FogComponent& fog = getComponent<FogComponent>();
    return fog.linearStart;
}

float Fog::getLinearEnd() const{
    FogComponent& fog = getComponent<FogComponent>();
    return fog.linearEnd;
}

float Fog::getSkyBlend() const{
    FogComponent& fog = getComponent<FogComponent>();
    return fog.skyBlend;
}

bool Fog::getHeightEnabled() const{
    return getComponent<FogComponent>().heightEnabled;
}

float Fog::getBaseHeight() const{
    return getComponent<FogComponent>().baseHeight;
}

float Fog::getHeightFalloff() const{
    return getComponent<FogComponent>().heightFalloff;
}

bool Fog::getVolumetricEnabled() const{
    return getComponent<FogComponent>().volumetricEnabled;
}

bool Fog::getVolumetricTemporal() const{
    return getComponent<FogComponent>().volumetricTemporal;
}

float Fog::getVolumetricDistance() const{
    return getComponent<FogComponent>().volumetricDistance;
}

float Fog::getVolumetricAnisotropy() const{
    return getComponent<FogComponent>().volumetricAnisotropy;
}

FogQuality Fog::getVolumetricQuality() const{
    return getComponent<FogComponent>().volumetricQuality;
}

void Fog::setType(FogType type){
    FogComponent& fog = getComponent<FogComponent>();
    fog.type = type;
}

void Fog::setColor(Vector3 color){
    FogComponent& fog = getComponent<FogComponent>();
    fog.color = Color::sRGBToLinear(color);
}

void Fog::setColor(float red, float green, float blue){
    setColor(Vector3(red, green, blue));
}

void Fog::setDensity(float density){
    FogComponent& fog = getComponent<FogComponent>();
    fog.density = density;
}

void Fog::setLinearStart(float start){
    FogComponent& fog = getComponent<FogComponent>();
    fog.linearStart = start;
}

void Fog::setLinearEnd(float end){
    FogComponent& fog = getComponent<FogComponent>();
    fog.linearEnd = end;
}

void Fog::setLinearStartEnd(float start, float end){
    FogComponent& fog = getComponent<FogComponent>();
    fog.linearStart = start;
    fog.linearEnd = end;
}

void Fog::setSkyBlend(float skyBlend){
    FogComponent& fog = getComponent<FogComponent>();
    fog.skyBlend = skyBlend;
}

void Fog::setHeightEnabled(bool heightEnabled){
    getComponent<FogComponent>().heightEnabled = heightEnabled;
}

void Fog::setBaseHeight(float baseHeight){
    getComponent<FogComponent>().baseHeight = baseHeight;
}

void Fog::setHeightFalloff(float heightFalloff){
    getComponent<FogComponent>().heightFalloff = heightFalloff;
}

void Fog::setVolumetricEnabled(bool volumetricEnabled){
    getComponent<FogComponent>().volumetricEnabled = volumetricEnabled;
}

void Fog::setVolumetricTemporal(bool volumetricTemporal){
    getComponent<FogComponent>().volumetricTemporal = volumetricTemporal;
}

void Fog::setVolumetricDistance(float volumetricDistance){
    getComponent<FogComponent>().volumetricDistance = volumetricDistance;
}

void Fog::setVolumetricAnisotropy(float volumetricAnisotropy){
    getComponent<FogComponent>().volumetricAnisotropy = volumetricAnisotropy;
}

void Fog::setVolumetricQuality(FogQuality volumetricQuality){
    getComponent<FogComponent>().volumetricQuality = volumetricQuality;
}

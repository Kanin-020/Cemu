#pragma once

#include <cstdint>

// Helpers de color del adaptador de Cemu. Desde CR-182 el SDK encuadra,
// escala y codifica el frame; aquí solo queda la conversión sRGB→lineal que
// aplica el host antes de publicar el DRC (CR-036).

namespace twinpad_yuv
{

// CR-036: conversion sRGB->lineal (bit exacto) con tabla LUT de 256 entradas
// construida en el arranque (nota: se llama desde los formatos *Srgb).
uint8_t SrgbToRgb(uint8_t value);

} // namespace twinpad_yuv

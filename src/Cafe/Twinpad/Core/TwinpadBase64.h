#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Codec base64url sin relleno compartido por los canales del adaptador
// (CR-035/CR-044/CR-126). El transporte ya no vive aquí: desde CR-182 lo
// aporta `client-sdk`; este módulo solo serializa campos del wire.
namespace twinpad_base64
{

std::string Base64Url(const uint8_t* data, size_t size);

// Decodificación estricta: rechaza la cadena entera ante un carácter inválido
// o un tamaño 4n+1 (mic_chunk/keyboard_input/amiibo_tag nunca adivinan).
bool DecodeBase64Url(const char* text, size_t size, std::vector<uint8_t>& out);

} // namespace twinpad_base64

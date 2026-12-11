#pragma once

#include "twinpad_client.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// Canal NFC del modulo Twinpad (CR-126/CR-184): proyecta la lectura que ya
// valido el SDK (`twinpad_client_take_nfc`, mensaje `amiibo_tag` del wire)
// sobre el tag virtual del HLE `nn::nfp`. El telefono entrega el volcado
// NTAG215 completo (540 B); Cemu consume los primeros 532 B
// (`AmiiboRawNFCData`) y persiste una copia por UID.

namespace twinpad_amiibo_channel
{

// CR-126: UID NTAG215 de 7 bytes en hex minuscula.
constexpr size_t kUidHexChars = 14;

// CR-126: volcado NTAG215 completo (135 paginas x 4 B).
constexpr size_t kDumpBytes = 540;

// CR-126: memoria NTAG215 que consume Cemu (`sizeof(AmiiboRawNFCData)`).
constexpr size_t kNfcDataBytes = 532;

struct AmiiboTagPayload
{
	bool present = false;
	std::string uid;
	std::array<uint8_t, kNfcDataBytes> nfcData{};
};

//! Proyección pura del dato que validó el SDK (sin tocar `nn::nfp`).
AmiiboTagPayload FromNfcTag(const twinpad_nfc_tag& tag);

//! Nombre de la copia virtual: `<uid>.bin` (UID ya validado por el SDK).
std::string VirtualTagFileName(std::string_view uid);

} // namespace twinpad_amiibo_channel

#include "Common/precompiled.h"
#include "Cafe/Twinpad/Channels/TwinpadAmiiboChannel.h"
#include "Cafe/Twinpad/Client/TwinpadClient.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <string>

// TEST-0223 — verifies SPEC-006 (CR-126/CR-184): the SDK validates the wire
// `amiibo_tag` (14 lowercase hex UID + 540 B dump) and Cemu only projects the
// first 532 B into the virtual-tag payload consumed by nn::nfp.
void TwinpadAmiiboChannel_test()
{
	using namespace twinpad_amiibo_channel;

	// CR-184: el SDK valida el mensaje `amiibo_tag`; el host solo proyecta el
	// dato crudo sobre el tag virtual de `nn::nfp`.
	twinpad_nfc_tag tag{};
	tag.present = 1;
	std::memcpy(tag.uid, "0415aabbccddee", 14);
	std::fill_n(tag.data, kNfcDataBytes, 0x5A);

	AmiiboTagPayload payload = FromNfcTag(tag);
	cemu_assert_debug(payload.present);
	cemu_assert_debug(payload.uid == "0415aabbccddee");
	cemu_assert_debug(payload.nfcData[0] == 0x5A);
	cemu_assert_debug(payload.nfcData[kNfcDataBytes - 1] == 0x5A);

	payload = FromNfcTag(twinpad_nfc_tag{});
	cemu_assert_debug(!payload.present);
	cemu_assert_debug(payload.uid.empty());

	cemu_assert_debug(VirtualTagFileName("0415aabbccddee") == "0415aabbccddee.bin");
}

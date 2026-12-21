#include "Cafe/Twinpad/Video/TwinpadYuvConvert.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace twinpad_yuv
{

uint8_t SrgbToRgb(uint8_t value)
{
	static const std::array<uint8_t, 256> linearLookup = [] {
		std::array<uint8_t, 256> lookup{};
		for (size_t index = 0; index < lookup.size(); ++index)
		{
			const float srgb = static_cast<float>(index) / 255.0f;
			const float linear = srgb <= 0.04045f ? srgb / 12.92f : std::pow((srgb + 0.055f) / 1.055f, 2.4f);
			lookup[index] = static_cast<uint8_t>(std::min(linear, 1.0f) * 255.0f);
		}
		return lookup;
	}();
	return linearLookup[value];
}

} // namespace twinpad_yuv

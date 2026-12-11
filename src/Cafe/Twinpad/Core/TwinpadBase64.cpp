#include "Cafe/Twinpad/Core/TwinpadBase64.h"

namespace twinpad_base64
{

namespace
{

constexpr char kBase64UrlAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

int DecodeCharBase(char c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '-') return 62;
	if (c == '_') return 63;
	return -1;
}

} // namespace

std::string Base64Url(const uint8_t* data, size_t size)
{
	const size_t remainder = size % 3;
	const size_t outputSize = size / 3 * 4 + (remainder ? remainder + 1 : 0);
	std::string result(outputSize, '\0');
	char* output = result.data();
	size_t inputIndex = 0;
	size_t outputIndex = 0;
	while (inputIndex + 3 <= size)
	{
		const uint32_t block = (static_cast<uint32_t>(data[inputIndex]) << 16)
			| (static_cast<uint32_t>(data[inputIndex + 1]) << 8)
			| static_cast<uint32_t>(data[inputIndex + 2]);
		output[outputIndex++] = kBase64UrlAlphabet[(block >> 18) & 63];
		output[outputIndex++] = kBase64UrlAlphabet[(block >> 12) & 63];
		output[outputIndex++] = kBase64UrlAlphabet[(block >> 6) & 63];
		output[outputIndex++] = kBase64UrlAlphabet[block & 63];
		inputIndex += 3;
	}
	if (remainder != 0)
	{
		const uint32_t block = (static_cast<uint32_t>(data[inputIndex]) << 16)
			| (remainder == 2 ? static_cast<uint32_t>(data[inputIndex + 1]) << 8 : 0);
		output[outputIndex++] = kBase64UrlAlphabet[(block >> 18) & 63];
		output[outputIndex++] = kBase64UrlAlphabet[(block >> 12) & 63];
		if (remainder == 2)
			output[outputIndex] = kBase64UrlAlphabet[(block >> 6) & 63];
	}
	return result;
}

bool DecodeBase64Url(const char* text, size_t size, std::vector<uint8_t>& out)
{
	out.clear();
	if (size == 0 || size % 4 == 1)
		return false;
	uint32_t buffer = 0;
	int bits = 0;
	for (size_t i = 0; i < size; ++i)
	{
		const int value = DecodeCharBase(text[i]);
		if (value < 0)
			return false;
		buffer = (buffer << 6) | static_cast<uint32_t>(value);
		bits += 6;
		if (bits >= 8)
		{
			bits -= 8;
			out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xff));
		}
	}
	return true;
}

} // namespace twinpad_base64

/*!
	\file
	\brief Class for converting JSON <-> CBOR.
	\authors Bliznets R.A. (r.bliznets@gmail.com)
	\version 1.0.0.0
	\date 29.08.2025
*/

#include "CJsonConvertor.h"
#include "esp_log.h"

static const char *TAG = "conv";

namespace
{
constexpr char kHexChars[] = "0123456789abcdef";

int hexNibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

bool decodeHexStrict(const std::string &hexString, std::vector<uint8_t> &out, std::string *error = nullptr)
{
	if ((hexString.length() & 1) != 0)
	{
		if (error != nullptr)
			*error = "Odd hex string length";
		return false;
	}
	std::vector<uint8_t> tmp(hexString.length() / 2);
	for (size_t i = 0; i < tmp.size(); ++i)
	{
		const int hi = hexNibble(hexString[2 * i]);
		const int lo = hexNibble(hexString[2 * i + 1]);
		if (hi < 0 || lo < 0)
		{
			if (error != nullptr)
				*error = "Invalid hex character in string: " + hexString.substr(2 * i, 2);
			return false;
		}
		tmp[i] = static_cast<uint8_t>((hi << 4) | lo);
	}
	out = std::move(tmp);
	return true;
}
} // namespace

#ifdef CONFIG_CBOR_BINARY_FIELD
namespace
{
bool isExtendedHexField(const std::string &key)
{
	return (key == CONFIG_CBOR_BINARY_FIELD_NAME) ||
		   (key == "mac") ||
		   (key == "uuid") ||
		   (key == "esp") ||
		   (key == "mark") ||
		   (key == "personal") ||
		   (key == "key");
}
} // namespace

/**
 * @brief Convert string data to binary format in JSON object
 * @param item JSON object to process
 * @param extended Enable CBOR+ext binary conversion
 *
 * This function recursively searches for fields with the configured binary field name
 * and converts their string values from hex representation to binary format.
 */
void CJsonConvertor::data2bin(json &item, bool extended, int depth)
{
	if (depth >= kMaxDepth)
		return;

	// Iterate through all key-value pairs in the JSON object
	for (auto &[key, val] : item.items())
	{
		const bool isBinaryKey = extended ? isExtendedHexField(key) : (key == CONFIG_CBOR_BINARY_FIELD_NAME);
		// Check if this is the configured binary field and it's a string
		if (isBinaryKey && val.is_string())
		{
			// Get the hex string value
			const std::string &hexString = val.template get_ref<const std::string &>();
			std::vector<uint8_t> data;
			if (decodeHexStrict(hexString, data))
			{
				val = json::binary(std::move(data));
			}
		}
		// Extended mode: also convert arrays of hex strings under CONFIG_CBOR_BINARY_FIELD_NAME (e.g. Codec2/AMR-WB frames)
		else if (extended && (key == CONFIG_CBOR_BINARY_FIELD_NAME) && val.is_array())
		{
			for (auto &elem : val)
			{
				if (elem.is_string())
				{
					const std::string &hexString = elem.template get_ref<const std::string &>();
					std::vector<uint8_t> data;
					if (decodeHexStrict(hexString, data))
					{
						elem = json::binary(std::move(data));
					}
				}
				else if (elem.is_object() || elem.is_array())
				{
					data2bin(elem, extended, depth + 1);
				}
			}
		}
		// If value is object or array, recursively process its contents
		else if ((val.is_object() || val.is_array()))
		{
			data2bin(val, extended, depth + 1);
		}
	}
}

/**
 * @brief Convert binary data to string format in JSON object
 * @param item JSON object to process
 *
 * This function recursively searches for binary data fields and converts them
 * back to hex string representation for JSON serialization.
 */
void CJsonConvertor::bin2data(json &item, int depth)
{
	if (depth >= kMaxDepth)
		return;

	// Iterate through all key-value pairs in the JSON object
	for (auto &[key, val] : item.items())
	{
		// Check if this value is binary data
		if (val.is_binary())
		{
			// Get reference to the binary data
			const auto &data = val.get_binary();
			std::string str;
			str.reserve(data.size() * 2);
			for (const uint8_t b : data)
			{
				str.push_back(kHexChars[b >> 4]);
				str.push_back(kHexChars[b & 0x0F]);
			}
			val = str;
		}
		// If value is object or array, recursively process its contents
		else if ((val.is_object() || val.is_array()))
		{
			bin2data(val, depth + 1);
		}
	}
}
#endif

/**
 * @brief Convert JSON object to CBOR binary format
 * @param src Source JSON object to convert
 * @return Vector containing CBOR binary data
 *
 * Converts JSON to CBOR format, with optional binary field processing if enabled.
 */
std::vector<uint8_t> CJsonConvertor::Json2Cbor(const json &src, bool extended)
{
	std::vector<std::uint8_t> res;
#ifdef CONFIG_CBOR_BINARY_FIELD
	// Work on a copy so caller's JSON object is never mutated in place
	json copy = src;
	data2bin(copy, extended);
	const json &source = copy;
#else
	(void)extended;
	const json &source = src;
#endif
	try
	{
		// Perform the actual JSON to CBOR conversion
		res = json::to_cbor(source);
	}
	catch (const std::exception &e)
	{
		// Log conversion errors
		ESP_LOGE(TAG, "%s", e.what());
	}
	return res;
}

/**
 * @brief Convert CBOR binary data to JSON object
 * @param src Source CBOR binary data to convert
 * @return JSON object
 *
 * Converts CBOR binary data to JSON format, with optional binary field processing if enabled.
 */
json CJsonConvertor::Cbor2Json(const std::vector<uint8_t> &src)
{
	return Cbor2Json(src.data(), src.size());
}

json CJsonConvertor::Cbor2Json(const uint8_t *data, size_t size)
{
	if ((data == nullptr) || (size == 0))
		return json();

	json res = json::from_cbor(data, data + size, true, false);
	if (res.is_discarded())
	{
		ESP_LOGE(TAG, "Failed to parse CBOR");
		return json();
	}
#ifdef CONFIG_CBOR_BINARY_FIELD
	// Convert binary data back to hex strings after JSON conversion
	bin2data(res);
#endif
	return res;
}

std::vector<uint8_t> CJsonConvertor::Str2Bin(const std::string &hexString, std::string &error)
{
	error.clear();
	std::vector<uint8_t> dt;
	if (!decodeHexStrict(hexString, dt, &error))
		return {};
	return dt;
}

std::string CJsonConvertor::Bin2Str(const std::vector<uint8_t> &bin)
{
	std::string str;
	str.reserve(bin.size() * 2);
	for (const uint8_t dt : bin)
	{
		str.push_back(kHexChars[dt >> 4]);
		str.push_back(kHexChars[dt & 0x0F]);
	}
	return str;
}

std::string CJsonConvertor::Bin2Str(const uint8_t *data, uint16_t size)
{
	if (data == nullptr || size == 0)
		return {};

	std::string str;
	str.reserve(static_cast<size_t>(size) * 2);
	for (size_t i = 0; i < size; i++)
	{
		str.push_back(kHexChars[data[i] >> 4]);
		str.push_back(kHexChars[data[i] & 0x0F]);
	}
	return str;
}

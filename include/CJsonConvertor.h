/*!
    \file
    \brief Class for converting JSON <-> CBOR.
    \authors Bliznets R.A. (r.bliznets@gmail.com)
    \version 1.0.0.0
    \date 29.08.2025
*/

#pragma once
#include "sdkconfig.h"

#include "CJsonType.h"

class CJsonConvertor
{
protected:
#ifdef CONFIG_CBOR_BINARY_FIELD
    static constexpr int kMaxDepth = 32;

    /**
     * @brief Convert hex string fields to binary data in JSON object
     * @param item JSON object to process
     * @param extended Convert extended binary fields (hex arrays in "data", plus mac/uuid/esp/mark/personal/key)
     * @param depth Current recursion depth
     *
     * Converts string values with the configured binary field name to binary format.
     */
    static void data2bin(json &item, bool extended = false, int depth = 0);

    /**
     * @brief Convert binary data fields to hex string in JSON object
     * @param item JSON object to process
     * @param depth Current recursion depth
     *
     * Converts binary data back to hex string representation for JSON serialization.
     */
    static void bin2data(json &item, int depth = 0);
#endif

public:
    /**
     * @brief Convert JSON object to CBOR binary format
     * @param src Source JSON object to convert
     * @param extended Enable CBOR+ext (hex arrays in "data" and extended hex fields)
     * @return Vector containing CBOR binary data
     */
    static std::vector<uint8_t> Json2Cbor(const json &src, bool extended = false);

    /**
     * @brief Convert CBOR binary data to JSON object
     * @param src Source CBOR binary data to convert
     * @return JSON object
     */
    static json Cbor2Json(const std::vector<uint8_t> &src);
    static json Cbor2Json(const uint8_t *data, size_t size);

    static std::vector<uint8_t> Str2Bin(const std::string &hexString, std::string &error);
    static std::string Bin2Str(const std::vector<uint8_t> &bin);
    static std::string Bin2Str(const uint8_t *data, uint16_t size);
};

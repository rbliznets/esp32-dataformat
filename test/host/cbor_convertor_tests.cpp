#include "CJsonConvertor.h"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
int checks = 0;

void check(bool condition, const std::string &message)
{
    ++checks;
    if (!condition)
        throw std::runtime_error(message);
}

void test_legacy_vs_extended_data_array()
{
    const json pkt = {
        {"packet", {
            {"net", 1},
            {"channel", 1},
            {"station", 22},
            {"pktid", 12},
            {"packets", json::array({
                {{"type", "amrwb"}, {"mode", 4}, {"data", json::array({
                    std::string(80, 'a'), std::string(80, 'b'),
                    std::string(80, 'c'), std::string(80, 'd'),
                    std::string(80, 'e'), std::string(80, 'f'),
                    std::string(80, '0'), std::string(80, '1')
                })}}
            })}
        }}
    };

    const auto cborLegacy = CJsonConvertor::Json2Cbor(pkt, false);
    const auto cborExt = CJsonConvertor::Json2Cbor(pkt, true);

    check(!cborLegacy.empty() && !cborExt.empty(), "CBOR outputs must be non-empty");
    // 8 frames * 40 bytes hex -> binary saves ~320 bytes
    check(cborExt.size() + 300 < cborLegacy.size(), "CBOR+ext must shrink hex arrays in 'data'");

    const json backLegacy = CJsonConvertor::Cbor2Json(cborLegacy);
    const json backExt = CJsonConvertor::Cbor2Json(cborExt.data(), cborExt.size());
    check(backLegacy == pkt, "legacy CBOR round-trip mismatch");
    check(backExt == pkt, "CBOR+ext array round-trip mismatch");
}

void test_extended_hex_fields_and_non_hex_safety()
{
    const json msg = {
        {"evt", {
            {"src", 123},
            {"air", false},
            {"tuple", json::array({
                {{"type", "beacon"}, {"devices", json::array({
                    {{"mac", "aabbccddeeff"}, {"rssi", -60}},
                    {{"uuid", "0123456789abcdef0123456789abcdef"}, {"major", 1}, {"minor", 2}, {"pwr", -59}, {"rssi", -65}}
                })}},
                {{"type", "audio"}, {"mode", 16}, {"data", std::string(480, '5')}}
            })}
        }},
        {"esp", "00112233445566778899aabbccddeeff"},
        {"protect", {{"mark", "fedcba98765432100123456789abcdef"}}},
        {"key", {{"personal", "0123456789abcdef0123456789abcdef"}, {"answer", "new key"}}},
        {"mac", true}, // boolean "mac" must stay boolean
        {"data", "not-a-hex-string"} // non-hex "data" must stay string
    };

    const auto cborLegacy = CJsonConvertor::Json2Cbor(msg, false);
    const auto cborExt = CJsonConvertor::Json2Cbor(msg, true);
    // mac(6) + uuid(16) + esp(16) + mark(16) + personal(16) = 70 bytes saved over legacy CBOR
    check(cborExt.size() + 65 < cborLegacy.size(), "CBOR+ext must shrink mac/uuid/esp/mark/personal");

    const json back = CJsonConvertor::Cbor2Json(cborExt.data(), cborExt.size());
    check(back == msg, "CBOR+ext full round-trip mismatch");
    check(back["mac"].is_boolean() && back["mac"].get<bool>(), "boolean mac preserved");
    check(back["key"].is_object() && back["key"]["answer"] == "new key", "object key preserved");
    check(back["data"] == "not-a-hex-string", "non-hex data preserved as string");
}

void test_cbor_error_handling()
{
    check(CJsonConvertor::Cbor2Json(nullptr, 0).is_null(), "null buffer yields null json");
    const uint8_t bad[] = {0xFF, 0xFF};
    check(CJsonConvertor::Cbor2Json(bad, sizeof(bad)).is_null(), "invalid CBOR yields null json");
}
} // namespace

int main()
{
    try
    {
        test_legacy_vs_extended_data_array();
        std::cout << "PASS legacy vs extended data arrays\n";
        test_extended_hex_fields_and_non_hex_safety();
        std::cout << "PASS extended hex fields and non-hex safety\n";
        test_cbor_error_handling();
        std::cout << "PASS CBOR error handling\n";
        std::cout << "CBOR convertor tests: 3 tests, " << checks << " checks passed\n";
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}

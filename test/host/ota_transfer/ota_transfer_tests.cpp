#include "CBufferSystem.h"
#include "COTASystem.h"
#include "CLittlefsSystem.h"
#include "esp_heap_caps.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace
{
const esp_partition_t runningPartition{8, "running"};
const esp_partition_t slotA{8, "slot_a"};
const esp_partition_t slotB{8, "slot_b"};
const esp_partition_t factory{8, "factory", ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY};
const esp_partition_t otaData{8192, "otadata", ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA};
const esp_partition_t *running = &runningPartition;
std::array<uint8_t, 8192> otaBytes;
esp_err_t stateResult = ESP_OK;
size_t readBytes = 0;
size_t failReadAt = otaBytes.size();
bool missingOtaData = false;
enum class FailAt { None, Partition, Begin, Write, End, Boot };
FailAt failure = FailAt::None;
const esp_partition_t *nextPartition = &slotA;
const esp_partition_t *writtenPartition = nullptr;
const esp_partition_t *bootPartition = &runningPartition;
std::vector<uint8_t> written;
std::string calls;
bool handleActive = false;
bool writeLocked = false;
esp_ota_img_states_t runningState = ESP_OTA_IMG_VALID;
esp_err_t confirmResult = ESP_OK;
esp_err_t timerStartResult = ESP_OK;
bool losesSelection = false;
bool dispatchDuringStop = false;
void (*timerCallback)(void *) = nullptr;
std::string trialCalls;
int timerIdentity;

void writeEvent(bool lock)
{
    assert(writeLocked != lock);
    writeLocked = lock;
}

json ota(json request)
{
    json cmd{{"ota", request}}, answer;
    COTASystem::command(cmd, answer);
    assert(!writeLocked);
    return answer.at("ota");
}

json otaZip(json request)
{
    json cmd{{"ota_zip", request}}, answer;
    COTASystem::command(cmd, answer);
    assert(!writeLocked);
    return answer.at("ota_zip");
}

json buf(CBufferSystem &buffer, json request)
{
    json cmd{{"buf", request}}, answer;
    bool cancel = true;
    buffer.command(cmd, answer, cancel);
    assert(!writeLocked && !cancel);
    // Exercise the actual wire representation as well as the JSON result shape.
    return json::parse(answer.dump()).at("buf");
}

void expectError(const json &result, const char *error)
{
    assert(result.at("error") == error && !result.contains("ok") && !result.contains("mode"));
}

void expectEnd(const json &result, size_t offset)
{
    assert(result.at("mode") == "end" && result.at("offset") == offset && !result.contains("error"));
}

void testStream()
{
    expectError(ota(true), "wrong format");
    expectError(ota({{"mode", "end"}}), "not started");
    expectError(ota({{"data", "E9"}}), "not started");
    expectError(ota({{"mode", "end"}, {"data", "E9"}}), "not started");
    assert(ota({{"mode", "begin"}}).at("mode") == "begin");
    expectError(ota({{"mode", "end"}}), "not started");
    assert(calls.empty());

    const auto first = ota({{"data", "E9aF"}, {"offset", 0}});
    assert(first.at("offset") == 2);
    assert((written == std::vector<uint8_t>{0xE9, 0xAF}));
    assert(calls == "PBW");

    for (const auto invalid : {"", "0", "E9F", "4x", "+F", "-1", " F", "F ", "0x", "AABBZZ"})
        expectError(ota({{"mode", "begin"}, {"data", invalid}}), "invalid hex data");
    expectError(ota({{"mode", "end"}, {"data", "E"}}), "invalid hex data");
    expectError(ota({{"mode", "end"}, {"data", false}}), "wrong format");
    expectError(ota({{"mode", 3}, {"data", "AA"}}), "wrong format");
    expectError(ota({{"mode", "unknown"}, {"data", "AA"}}), "wrong format");
    expectError(ota({{"mode", "begin"}, {"offset", 0}}), "wrong format");
    for (const auto &badOffset : {json(-1), json(2.0), json(true), json("2"), json(nullptr)})
        expectError(ota({{"data", "12"}, {"offset", badOffset}}), "invalid offset");
    for (const auto badOffset : {uint64_t{0}, uint64_t{3}, UINT64_MAX})
    {
        const auto result = ota({{"data", "12"}, {"offset", badOffset}});
        expectError(result, "offset mismatch");
        assert(result.at("offset") == 2);
    }
    const auto notZero = ota({{"mode", "begin"}, {"data", "E9"}, {"offset", 2}});
    expectError(notZero, "offset mismatch");
    assert(notZero.at("offset") == 0);
    expectError(ota({{"data", "01020304050607"}}), "data exceeds update partition");
    assert(calls == "PBW");
    assert(ota({{"data", "12"}, {"offset", 2}}).at("offset") == 3);

    // Explicit begin replaces an active transfer and standalone end selects the saved partition.
    const auto  restarted = ota({{"mode", "begin"}, {"data", "E9"}, {"offset", 0}});
    assert(restarted.at("mode") == "begin" && restarted.at("offset") == 1);
    assert(calls == "PBWWAPBW");
    assert(ota({{"data", "0a"}}).at("offset") == 2); // Legacy data-only chunk.
    nextPartition = &slotB;
    expectEnd(ota({{"mode", "end"}}), 2);
    assert(bootPartition == &slotA && calls == "PBWWAPBWWES");
}

void testCombinedEnd()
{
    assert(ota({{"mode", "begin"}}).at("mode") == "begin");
    const json final{{"mode", "end"}, {"data", "E901"}, {"offset", 0}};
    expectEnd(ota(final), 2);
    assert(calls == "PBWES");
    const auto duplicate = ota(final);
    expectError(duplicate, "firmware already staged");
    assert(duplicate.at("offset") == 2);
    expectError(ota({{"mode", "end"}, {"data", "E901"}}), "firmware already staged");
    expectError(ota({{"data", "78"}}), "firmware already staged");
    expectError(ota({{"mode", "begin"}, {"data", "E9"}, {"offset", 0}}), "firmware already staged");
    expectError(ota({{"mode", "begin"}}), "firmware already staged");
    COTASystem::abort();
    expectEnd(ota({{"mode", "end"}}), 2);
    const uint8_t data = 0xE9;
    expectError(COTASystem::update(&data, 1), "firmware already staged");
    assert(calls == "PBWES" && bootPartition == &slotA);
}

void testBuffer()
{
    CBufferSystem buffer;
    const json update{{"ota", true}};
    expectError(buf(buffer, update), "Buf wasn't created");
    for (const auto &request : {R"({"create":0})", R"({"create":4294967297})", R"({"create":4,"part":0})",
                               R"({"create":4,"part":65537})", R"({"create":65537,"part":1})"})
        expectError(buf(buffer, json::parse(request)), "Invalid buffer size or part");
    assert(buf(buffer, json::parse(R"({"create":3,"part":2})")).contains("ok"));
    uint8_t first[]{0, 0, 0xE9, 0x01};
    uint8_t last[]{1, 0, 0xAB};
    buffer.addData(first, 1);
    buffer.addData(first, 3);
    buffer.addData(last, sizeof(last));
    expectError(buf(buffer, update), "Buf is incomplete");
    assert(calls.empty());
    buffer.addData(first, sizeof(first));

    const struct
    {
        FailAt at;
        const char *error;
        const char *expectedCalls;
    } failures[]{
        {FailAt::Partition, "update partition failed", "P"},
        {FailAt::Begin, "esp_ota_begin failed", "PB"},
        {FailAt::Write, "esp_ota_write failed", "PBWA"},
        {FailAt::End, "esp_ota_end failed", "PBWE"},
        {FailAt::Boot, "esp_ota_set_boot_partition failed", "PBWES"}};
    for (const auto &item : failures)
    {
        failure = item.at;
        calls.clear();
        expectError(buf(buffer, update), item.error);
        expectError(ota({{"data", "E9"}}), "not started");
        assert(calls == item.expectedCalls && !handleActive && bootPartition == &runningPartition);
    }
    assert((written == std::vector<uint8_t>{0xE9, 0x01, 0xAB}));
    failure = FailAt::None;
    calls.clear();
    assert(buf(buffer, update).at("ok") == "firmware was saved");
    expectError(buf(buffer, update), "firmware already staged");
    expectEnd(ota({{"mode", "end"}}), 3);
    assert(calls == "PBWES" && bootPartition == &slotA);
}

// Model the state left by buf.rd without creating a host /spiffs directory.
class FileBuffer : public CBufferSystem
{
public:
    void loadFixture()
    {
        assert(init(3));
        mPart = 2;
        mLastPart = 1;
        mParts = static_cast<uint8_t *>(heap_caps_calloc(2, 1, MALLOC_CAP_DEFAULT));
        assert(mParts != nullptr);
        mParts[0] = 1;
        mParts[1] = 1;
        mRead = true;
        const uint8_t contents[]{0xE9, 0x0D, 0x0A};
        std::memcpy(mBuffer, contents, sizeof(contents));
    }
};

void testFileBuffer()
{
    FileBuffer buffer;
    buffer.loadFixture();
    uint32_t size = 0;
    uint16_t index = 0;
    assert(buffer.getData(size, index) && size == 2 && index == 0);
    assert(buffer.getData(size, index) && size == 1 && index == 1);
    assert(!buffer.getData(size, index));
    assert(buf(buffer, {{"ota", true}, {"free", true}}).at("ok") == "firmware was saved");
    expectError(buf(buffer, {{"ota", true}}), "Buf wasn't created");
    assert((written == std::vector<uint8_t>{0xE9, 0x0D, 0x0A}));
}

void testMissingState()
{
    // The bootloader selected a trial, but the SDK cannot map otadata.
    runningState = ESP_OTA_IMG_PENDING_VERIFY;
    stateResult = ESP_ERR_NOT_FOUND;
    otaBytes.fill(0xff);
    otaBytes[4096] = 2; // A record in the second sector must forbid a normal boot.
    bool pending = true;
    assert(COTASystem::init(pending) == ESP_ERR_INVALID_STATE && !pending);
    assert(readBytes == otaBytes.size() && trialCalls.empty());

    otaBytes.fill(0xff);
    otaBytes.back() = 0; // Checking only the two headers is not enough.
    readBytes = 0;
    assert(COTASystem::init(pending) == ESP_ERR_INVALID_STATE && !pending);
    assert(readBytes == otaBytes.size());

    otaBytes.fill(0xff);
    failReadAt = 4096;
    readBytes = 0;
    assert(COTASystem::init(pending) == ESP_FAIL && !pending);
    assert(readBytes == failReadAt && trialCalls.empty());

    failReadAt = otaBytes.size();
    readBytes = 0;
    assert(COTASystem::init(pending) == ESP_OK && !pending); // Proven serial installation.
    assert(readBytes == otaBytes.size() && trialCalls.empty());

    missingOtaData = true;
    assert(COTASystem::init(pending) == ESP_ERR_NOT_FOUND && !pending);
    stateResult = ESP_ERR_NOT_SUPPORTED;
    assert(COTASystem::init(pending) == ESP_ERR_NOT_SUPPORTED && !pending);
    running = &factory;
    assert(COTASystem::init(pending) == ESP_OK && !pending);
}

void testTrial(std::string_view scenario)
{
    runningState = ESP_OTA_IMG_PENDING_VERIFY;
    if (scenario == "trial-no-timer")
        timerStartResult = ESP_FAIL;
    bool pending = false;
    assert(COTASystem::init(pending) == timerStartResult && pending);
    if (scenario == "trial-no-timer")
    {
        assert(timerCallback == nullptr && trialCalls == "csd");
    }
    else
    {
        assert(timerCallback != nullptr && trialCalls == "cs");
    }

    // OTA commands and buffer updates must be blocked during an unconfirmed trial.
    expectError(ota({{"mode", "begin"}}), "OTA unavailable during firmware trial");
    const uint8_t dummy = 0xE9;
    expectError(COTASystem::update(&dummy, 1), "OTA unavailable during firmware trial");

    if (scenario == "trial-timeout")
    {
        timerCallback(nullptr);
        assert(COTASystem::confirmFirmware(true) == ESP_ERR_INVALID_STATE);
        assert(trialCalls == "csrd" && timerCallback == nullptr); // Rollback failed without reboot; timer released, validation stays closed.
    }
    else if (scenario == "trial-no-timer")
    {
        assert(COTASystem::confirmFirmware(false) == ESP_FAIL);
        assert(trialCalls == "csdr");
    }
    else if (scenario == "trial-confirm-error" || scenario == "trial-lost-selection")
    {
        confirmResult = ESP_FAIL;
        losesSelection = scenario == "trial-lost-selection";
        assert(COTASystem::confirmFirmware(true) == ESP_FAIL);
        // Never mark the old application's metadata invalid after a flash failure.
        assert(trialCalls == (losesSelection ? "cstdv" : "cstdvr"));
    }
    else
    {
        // Simulate an already dispatched callback reaching the gate during stop().
        dispatchDuringStop = true;
        assert(COTASystem::confirmFirmware(true) == ESP_OK);
        assert(COTASystem::confirmFirmware(false) == ESP_ERR_INVALID_STATE);
        assert(trialCalls == "cstdv" && runningState == ESP_OTA_IMG_VALID);
    }
}
}

const char *esp_err_to_name(esp_err_t) { return "mock"; }
const esp_partition_t *esp_ota_get_running_partition() { return running; }
const esp_partition_t *esp_ota_get_boot_partition() { return bootPartition; }
esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition, esp_ota_img_states_t *state)
{
    assert(partition == running);
    if (stateResult == ESP_OK)
        *state = runningState;
    return stateResult;
}
const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_DATA_OTA && label == nullptr);
    return missingOtaData ? nullptr : &otaData;
}
esp_err_t esp_partition_read_raw(const esp_partition_t *part, size_t offset, void *dst, size_t size)
{
    assert(part == &otaData && offset == readBytes && offset + size <= otaBytes.size());
    if (offset == failReadAt)
        return ESP_FAIL;
    std::memcpy(dst, otaBytes.data() + offset, size);
    readBytes += size;
    return ESP_OK;
}
esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot()
{
    assert(bootPartition == &runningPartition);
    trialCalls += 'r';
    return ESP_FAIL;
}
esp_err_t esp_ota_mark_app_valid_cancel_rollback()
{
    trialCalls += 'v';
    if (losesSelection)
        bootPartition = &slotA;
    if (confirmResult == ESP_OK)
        runningState = ESP_OTA_IMG_VALID;
    return confirmResult;
}
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *timer)
{
    trialCalls += 'c';
    timerCallback = args->callback;
    *timer = &timerIdentity;
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t us)
{
    assert(timer == &timerIdentity && us == 30'000'000);
    trialCalls += 's';
    return timerStartResult;
}
esp_err_t esp_timer_stop_blocking(esp_timer_handle_t timer, uint32_t)
{
    assert(timer == &timerIdentity);
    trialCalls += 't';
    if (dispatchDuringStop)
        timerCallback(nullptr);
    return ESP_OK;
}
esp_err_t esp_timer_delete(esp_timer_handle_t timer)
{
    assert(timer == &timerIdentity);
    trialCalls += 'd';
    timerCallback = nullptr;
    return ESP_OK;
}
bool CLittlefsSystem::writeBuffer(const char *, uint8_t *, uint32_t, bool) { return false; }

const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *)
{
    assert(writeLocked);
    calls += 'P';
    return failure == FailAt::Partition ? nullptr : nextPartition;
}

esp_err_t esp_ota_begin(const esp_partition_t *partition, size_t size, esp_ota_handle_t *handle)
{
    assert(writeLocked && !handleActive && size == OTA_WITH_SEQUENTIAL_WRITES && partition == nextPartition);
    calls += 'B';
    if (failure == FailAt::Begin)
        return ESP_FAIL;
    handleActive = true;
    *handle = 7;
    written.clear();
    writtenPartition = partition;
    return ESP_OK;
}

esp_err_t esp_ota_write(esp_ota_handle_t handle, const void *data, size_t size)
{
    assert(writeLocked && handleActive && handle == 7 && size > 0);
    calls += 'W';
    if (failure == FailAt::Write)
        return ESP_FAIL;
    const auto *bytes = static_cast<const uint8_t *>(data);
    written.insert(written.end(), bytes, bytes + size);
    return ESP_OK;
}

esp_err_t esp_ota_end(esp_ota_handle_t handle)
{
    assert(writeLocked && handleActive && handle == 7);
    calls += 'E';
    handleActive = false; // The SDK consumes the handle on failure as well as success.
    return failure == FailAt::End ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_ota_abort(esp_ota_handle_t handle)
{
    assert(handleActive && handle == 7);
    calls += 'A';
    handleActive = false;
    return ESP_OK;
}

esp_err_t esp_ota_set_boot_partition(const esp_partition_t *partition)
{
    assert(writeLocked && !handleActive && partition == writtenPartition);
    calls += 'S';
    if (failure == FailAt::Boot)
        return ESP_FAIL;
    bootPartition = partition;
    return ESP_OK;
}

void testZipZlib()
{
    // Real zlib stream of 37-byte repetitive image: E9 + "ABCD"*4 + "0123456789"*2
    const esp_partition_t bigSlot{64, "slot_big"};
    nextPartition = &bigSlot;
    const std::string p2Zlib = "789c7be9e8e4ec828c0d0c8d8c4d4ccdcc2d2c112c00c29e092c"; // 26 bytes -> 37 bytes
    const std::vector<uint8_t> expected = {
        0xE9, 'A','B','C','D','A','B','C','D','A','B','C','D','A','B','C','D',
        '0','1','2','3','4','5','6','7','8','9','0','1','2','3','4','5','6','7','8','9'};

    assert(otaZip({{"mode", "begin"}}).at("mode") == "begin");
    // Cannot mix raw "ota" into active "ota_zip" session
    expectError(ota({{"data", "E9"}}), "not started");

    // Feed compressed data in tiny 3-byte chunks (6 hex chars)
    size_t rxOfs = 0;
    for (size_t pos = 0; pos < p2Zlib.size(); pos += 6)
    {
        const std::string chunk = p2Zlib.substr(pos, 6);
        const auto r = otaZip({{"offset", rxOfs}, {"data", chunk}});
        assert(!r.contains("error"));
        rxOfs += chunk.size() / 2;
        assert(r.at("offset") == rxOfs);
    }
    const auto done = otaZip({{"mode", "end"}});
    assert(done.at("mode") == "end");
    assert(done.at("offset") == p2Zlib.size() / 2);
    assert(done.at("written") == expected.size());
    assert(written == expected);
    assert(bootPartition == &bigSlot);

    // Retried final end recovers acknowledgement
    const auto retry = otaZip({{"mode", "end"}});
    assert(retry.at("mode") == "end" && retry.at("offset") == p2Zlib.size() / 2 && retry.at("written") == expected.size());
}

void testZipGzip()
{
    // Real gzip stream with FNAME="fw.bin" of the 37-byte image
    const esp_partition_t bigSlot{64, "slot_big"};
    nextPartition = &bigSlot;
    const std::string p2Gzip =
        "1f8b08080000000002ff66772e62696e007be9e8e4ec828c0d0c8d8c4d4ccdcc2d2c112c00df4d0b9825000000";
    const std::vector<uint8_t> expected = {
        0xE9, 'A','B','C','D','A','B','C','D','A','B','C','D','A','B','C','D',
        '0','1','2','3','4','5','6','7','8','9','0','1','2','3','4','5','6','7','8','9'};

    assert(otaZip({{"mode", "begin"}}).at("mode") == "begin");
    // Feed 1 byte at a time to stress gzip header + deflate + trailer state machine
    size_t rxOfs = 0;
    for (size_t pos = 0; pos < p2Gzip.size(); pos += 2)
    {
        const auto r = otaZip({{"offset", rxOfs}, {"data", p2Gzip.substr(pos, 2)}});
        assert(!r.contains("error"));
        rxOfs += 1;
        assert(r.at("offset") == rxOfs);
    }
    const auto done = otaZip({{"mode", "end"}});
    assert(done.at("mode") == "end");
    assert(done.at("offset") == p2Gzip.size() / 2);
    assert(done.at("written") == expected.size());
    assert(written == expected);
}

void testZipErrors()
{
    const esp_partition_t bigSlot{64, "slot_big"};
    nextPartition = &bigSlot;

    // 1. Uncompressed 0xE9 header rejected by ota_zip
    assert(otaZip({{"mode", "begin"}}).at("mode") == "begin");
    expectError(otaZip({{"offset", 0}, {"data", "e9010203"}}), "unsupported compressed header");

    // 2. Corrupted zlib Adler-32 checksum
    assert(otaZip({{"mode", "begin"}}).at("mode") == "begin");
    expectError(otaZip({{"offset", 0}, {"data", "789c7bc9c8c4ccc2cac60e0007a40107"}}), "zlib checksum mismatch");

    // 3. Corrupted gzip CRC32
    assert(otaZip({{"mode", "begin"}}).at("mode") == "begin");
    expectError(otaZip({{"offset", 0},
                        {"data", "1f8b08080000000002ff6d616e65742e62696e007bc9c8c4ccc2cac60e00d556351508000000"}}),
                "gzip crc mismatch");

    // 4. Truncated stream caught on end
    assert(otaZip({{"mode", "begin"}}).at("mode") == "begin");
    assert(!otaZip({{"offset", 0}, {"data", "789c7bc9c8"}}).contains("error"));
    expectError(otaZip({{"mode", "end"}}), "truncated compressed stream");

    // 5. Unpacked image exceeding small 8-byte partition (zip-bomb guard)
    nextPartition = &slotA; // 8 bytes
    const std::string p2Zlib = "789c7be9e8e4ec828c0d0c8d8c4d4ccdcc2d2c112c00c29e092c"; // unpacks to 37 bytes
    assert(otaZip({{"mode", "begin"}}).at("mode") == "begin");
    expectError(otaZip({{"offset", 0}, {"data", p2Zlib}}), "data exceeds update partition");
}

void testZipBuffer()
{
    // COTASystem::update() transparently unpacks zlib/gzip buffers
    nextPartition = &slotA; // 8 bytes
    const std::vector<uint8_t> p1Gzip = {
        0x1f,0x8b,0x08,0x08,0x00,0x00,0x00,0x00,0x02,0xff,0x6d,0x61,0x6e,0x65,0x74,0x2e,0x62,0x69,0x6e,0x00,
        0x7b,0xc9,0xc8,0xc4,0xcc,0xc2,0xca,0xc6,0x0e,0x00,0xd5,0x56,0x35,0x14,0x08,0x00,0x00,0x00};
    const auto r = COTASystem::update(p1Gzip.data(), static_cast<uint32_t>(p1Gzip.size()));
    assert(r.at("ok") == "firmware was saved");
    assert((written == std::vector<uint8_t>{0xE9, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07}));
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    COTASystem::addWriteEvent(&writeEvent);
    const std::string_view scenario = argv[1];
    if (scenario == "stream") testStream();
    else if (scenario == "combined-end") testCombinedEnd();
    else if (scenario == "buffer") testBuffer();
    else if (scenario == "file-buffer") testFileBuffer();
    else if (scenario == "ota-state-not-found") testMissingState();
    else if (scenario == "zip-zlib") testZipZlib();
    else if (scenario == "zip-gzip") testZipGzip();
    else if (scenario == "zip-errors") testZipErrors();
    else if (scenario == "zip-buffer") testZipBuffer();
    else if (scenario.starts_with("trial-")) testTrial(scenario);
    else return 1;
    COTASystem::removeWriteEvent(&writeEvent);
    assert(!writeLocked && !handleActive);
    std::printf("PASS %s\n", argv[1]);
}
